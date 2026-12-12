#include <sys/attr.h>
#include <sys/stat.h>
#include <sys/vnode.h>

#include <dirent.h>
#include <dispatch/dispatch.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <os/lock.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { BUFFER_SIZE = 128 * 1024, DEFAULT_JOB_LIMIT = 4, MAX_JOBS = 64 };

struct options {
    unsigned jobs;
    bool apparent;
    bool one_device;
};

struct task {
    struct task *next;
    size_t length;
    char path[];  // Relative to the open root, empty for the root itself.
};

struct identity {
    ino_t ino;
    dev_t dev;
    bool used;
};

struct total {
    uint64_t bytes;
    bool overflow;
};

struct scan {
    struct options options;
    const char *root;
    int rootfd;
    dev_t device;

    dispatch_group_t group;
    os_unfair_lock lock;
    struct task *pending;
    unsigned active;
    bool paused;
    struct total total;
    bool failed;

    os_unfair_lock seen_lock;
    struct identity *seen;
    size_t capacity, count;
};

struct worker {
    struct scan *scan;
    unsigned char *buffer;
    struct task *parent;
    int parentfd;
    bool retry;
    struct total total;
    bool failed;
};

static void *allocate(size_t bytes)
{
    void *p = malloc(bytes);
    if (!p)
        err(1, "malloc");
    return p;
}

static size_t slot(struct identity *table, size_t capacity, dev_t dev, ino_t ino)
{
    uint64_t hash = ino ^ ((uint64_t)(uint32_t)dev << 32);
    hash ^= hash >> 33;
    hash *= UINT64_C(0xff51afd7ed558ccd);
    hash ^= hash >> 33;
    size_t i = hash & (capacity - 1);
    while (table[i].used && (table[i].ino != ino || table[i].dev != dev))
        i = (i + 1) & (capacity - 1);
    return i;
}

// Only directories and multiply linked files need an entry in this set.
static bool first_visit(struct scan *s, dev_t dev, ino_t ino)
{
    os_unfair_lock_lock(&s->seen_lock);
    if (s->count >= s->capacity / 2) {
        size_t capacity = s->capacity ? 2 * s->capacity : 256;
        struct identity *table = calloc(capacity, sizeof(*table));
        if (!table)
            err(1, "calloc");
        for (size_t i = 0; i < s->capacity; i++) {
            struct identity key = s->seen[i];
            if (key.used)
                table[slot(table, capacity, key.dev, key.ino)] = key;
        }
        free(s->seen);
        s->seen = table;
        s->capacity = capacity;
    }

    size_t i = slot(s->seen, s->capacity, dev, ino);
    bool fresh = !s->seen[i].used;
    if (fresh) {
        s->seen[i] = (struct identity){ .ino = ino, .dev = dev, .used = true };
        s->count++;
    }
    os_unfair_lock_unlock(&s->seen_lock);
    return fresh;
}

static void report(struct worker *w, const char *dir, const char *name, int error)
{
    const char *root = w->scan->root;
    const char *slash = (*dir || *name) && root[strlen(root) - 1] != '/' ? "/" : "";
    // warnc writes the prefix, formatted path and error text separately.
    flockfile(stderr);
    warnc(error, "%s%s%s%s%s", root, slash, dir, *dir && *name ? "/" : "", name);
    funlockfile(stderr);
    w->failed = true;
}

static void run_worker(void *context);

static void enqueue(struct scan *s, const char *parent, const char *name)
{
    size_t prefix = strlen(parent);
    size_t length = strlen(name) + 1;
    struct task *task = allocate(sizeof(*task) + prefix + 1 + length);
    if (prefix) {
        memcpy(task->path, parent, prefix);
        task->path[prefix++] = '/';
    }
    memcpy(task->path + prefix, name, length);
    task->length = prefix + length - 1;

    os_unfair_lock_lock(&s->lock);
    task->next = s->pending;
    s->pending = task;
    // The caller can drain one subtree itself, even with -j 1.
    bool launch = task->next && !s->paused && s->active < s->options.jobs;
    if (launch)
        s->active++;
    os_unfair_lock_unlock(&s->lock);

    if (launch)
        dispatch_group_async_f(s->group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                               s, run_worker);
}

static void add_bytes(struct total *total, uint64_t bytes)
{
    total->overflow |= __builtin_add_overflow(total->bytes, bytes, &total->bytes);
}

static void add_stat(struct total *total, const struct stat *st, bool apparent)
{
    uint64_t bytes;
    if (apparent) {
        if (st->st_size < 0) {
            total->overflow = true;
            return;
        }
        bytes = (uint64_t)st->st_size;
    } else if (__builtin_mul_overflow(st->st_blocks, 512, &bytes)) {
        total->overflow = true;
        return;
    }
    add_bytes(total, bytes);
}

static bool dot_entry(const char *name)
{
    return name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]));
}

// A failed open has consumed no entries. Leave the task for a serial pass
// after other workers have released their descriptors.
static void open_error(struct worker *w, const char *dir, int error)
{
    if (error == EMFILE && w->scan->options.jobs > 1)
        w->retry = true;
    else
        report(w, dir, "", error);
}

static bool begin_directory(struct worker *w, const struct stat *st)
{
    if (!first_visit(w->scan, st->st_dev, st->st_ino))
        return false;
    add_stat(&w->total, st, w->scan->options.apparent);
    return true;
}

// Used for filesystems that omit requested attributes or lack bulk enumeration.
static void stat_entry(struct worker *w, int fd, const char *dir, const char *name)
{
    struct stat st;
    if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) < 0)
        report(w, dir, name, errno);
    else if (S_ISDIR(st.st_mode)) {
        if (!w->scan->options.one_device || st.st_dev == w->scan->device)
            enqueue(w->scan, dir, name);
    } else if (st.st_nlink <= 1 || first_visit(w->scan, st.st_dev, st.st_ino))
        add_stat(&w->total, &st, w->scan->options.apparent);
}

static void read_entries(struct worker *w, int fd, const char *dir, const struct stat *st)
{
    // readdir and getattrlistbulk must not share a directory stream.
    int other = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (other < 0) {
        open_error(w, dir, errno);
        return;
    }
    DIR *stream = fdopendir(other);
    if (!stream) {
        open_error(w, dir, errno);
        close(other);
        return;
    }
    if (!begin_directory(w, st)) {
        closedir(stream);
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(stream);
        if (!entry) {
            if (errno)
                report(w, dir, "", errno);
            break;
        }
        if (!dot_entry(entry->d_name))
            stat_entry(w, fd, dir, entry->d_name);
    }
    closedir(stream);
}

// FSOPT_PACK_INVAL_ATTRS gives fixed offsets even when an attribute is absent.
// Darwin packs fields on 4-byte boundaries. File fields are absent for directories.
#pragma pack(push, 4)
struct bulk_header {
    uint32_t length;
    attribute_set_t returned;
    uint32_t error;
    attrreference_t name;
    fsobj_type_t type;
    uint64_t ino;
};

struct bulk_file {
    uint32_t links;
    off_t size;
};
#pragma pack(pop)

static void read_bulk(struct worker *w, int fd, const char *dir, const struct stat *st)
{
    struct scan *s = w->scan;
    struct attrlist attrs = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_ERROR | ATTR_CMN_NAME |
                      ATTR_CMN_OBJTYPE | ATTR_CMN_FILEID,
        .fileattr = ATTR_FILE_LINKCOUNT |
                    (s->options.apparent ? ATTR_FILE_DATALENGTH : ATTR_FILE_ALLOCSIZE)
    };
    bool first = true;
    for (;;) {
        int n = getattrlistbulk(fd, &attrs, w->buffer, BUFFER_SIZE, FSOPT_PACK_INVAL_ATTRS);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (first && (errno == ENOTSUP || errno == EOPNOTSUPP ||
                          errno == EINVAL || errno == ENOSYS))
                read_entries(w, fd, dir, st);
            else if (first && errno == EMFILE)
                open_error(w, dir, errno);
            else
                report(w, dir, "", errno);
            return;
        }
        // Claim the directory only after opening its stream has succeeded.
        // Otherwise an EMFILE retry would be discarded as already visited.
        if (first && !begin_directory(w, st))
            return;
        if (n == 0)
            return;
        first = false;

        const unsigned char *p = w->buffer;
        const unsigned char *end = p + BUFFER_SIZE;
        for (int i = 0; i < n; i++) {
            struct bulk_header h;
            if ((size_t)(end - p) < sizeof(h))
                goto malformed;
            memcpy(&h, p, sizeof(h));
            if (h.length < sizeof(h) || h.length > (size_t)(end - p))
                goto malformed;
            const unsigned char *record = p;
            p += h.length;

            attrgroup_t common = h.returned.commonattr;
            int error = (common & ATTR_CMN_ERROR) ? (int)h.error : 0;
            if (!(common & ATTR_CMN_NAME)) {
                report(w, dir, "", error ? error : EIO);
                continue;
            }
            if (h.name.attr_dataoffset < 0 || !h.name.attr_length)
                goto malformed;
            size_t offset = offsetof(struct bulk_header, name) + (size_t)h.name.attr_dataoffset;
            if (offset < sizeof(h) || offset >= h.length || h.name.attr_length > h.length - offset)
                goto malformed;
            const char *name = (const char *)record + offset;
            if (name[h.name.attr_length - 1] != '\0' || !*name)
                goto malformed;
            if (dot_entry(name))
                continue;

            if (error) {
                report(w, dir, name, error);
            } else if ((common & ATTR_CMN_OBJTYPE) && h.type == VDIR) {
                // Bulk attributes describe the covered directory at a mount point.
                // With -x inspect the mounted root before queuing an open.
                if (s->options.one_device)
                    stat_entry(w, fd, dir, name);
                else
                    enqueue(s, dir, name);
            } else if (!(common & ATTR_CMN_OBJTYPE) || !(common & ATTR_CMN_FILEID) ||
                       (h.returned.fileattr & attrs.fileattr) != attrs.fileattr) {
                stat_entry(w, fd, dir, name);
            } else {
                struct bulk_file file;
                if (offset < sizeof(h) + sizeof(file))
                    goto malformed;
                memcpy(&file, record + sizeof(h), sizeof(file));
                if (file.size < 0)
                    report(w, dir, name, EOVERFLOW);
                else if (file.links <= 1 || first_visit(s, st->st_dev, h.ino))
                    add_bytes(&w->total, (uint64_t)file.size);
            }
        }
    }

malformed:
    report(w, dir, "", EIO);
}

static void release_parent(struct worker *w)
{
    if (w->parent) {
        close(w->parentfd);
        free(w->parent);
        w->parent = NULL;
    }
}

static int open_subdir(struct worker *w, struct task *task)
{
    int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
#ifdef O_NOFOLLOW_ANY
    flags |= O_NOFOLLOW_ANY;
#else
    flags |= O_NOFOLLOW;
#endif
    char *path = task->path;
    size_t length = task->length;
    // The LIFO stack usually gives us a child of the directory just scanned.
    // Keep at most one parent per worker, releasing it even on a cache miss.
    if (w->parent) {
        size_t n = w->parent->length;
        if (length > n && path[n] == '/' && length - n - 1 < PATH_MAX &&
            memcmp(path, w->parent->path, n) == 0) {
            int child = openat(w->parentfd, path + n + 1, flags);
            int error = errno;
            release_parent(w);
            if (child >= 0 || error != EMFILE) {
                errno = error;
                return child;
            }
            // Under pressure, try again from the root with the cache released.
        } else {
            release_parent(w);
        }
    }

    // A different worker may have queued this path. Use the longest complete
    // prefix that fits each openat instead of replaying one component at a time.
    int rootfd = w->scan->rootfd;
    int fd = rootfd;
    for (;;) {
        char *slash = NULL;
        if (length >= PATH_MAX) {
            slash = path + PATH_MAX - 1;
            while (slash > path && *slash != '/')
                slash--;
            if (slash == path) {
                if (fd != rootfd)
                    close(fd);
                errno = ENAMETOOLONG;
                return -1;
            }
            *slash = '\0';
        }
        int next = openat(fd, path, flags);
        int error = errno;
        if (slash)
            *slash = '/';
        if (fd != rootfd)
            close(fd);
        if (next < 0) {
            errno = error;
            return -1;
        }
        if (!slash)
            return next;
        fd = next;
        length -= (size_t)(slash - path) + 1;
        path = slash + 1;
    }
}

static void scan_directory(struct worker *w, struct task *task)
{
    struct scan *s = w->scan;
    char *path = task->path;
    int fd = *path ? open_subdir(w, task) : s->rootfd;
    if (fd < 0) {
        open_error(w, path, errno);
        return;
    }

    // Use the opened directory's identity, including at mount points and firmlinks.
    struct stat st;
    if (fstat(fd, &st) < 0) {
        report(w, path, "", errno);
    } else if (!s->options.one_device || st.st_dev == s->device) {
        read_bulk(w, fd, path, &st);
        if (!w->retry && task->length >= PATH_MAX / 2) {
            w->parent = task;
            w->parentfd = fd;
            return;
        }
    }
    if (fd != s->rootfd)
        close(fd);
}

static void run_worker(void *context)
{
    struct scan *s = context;
    struct worker w = { .scan = s, .buffer = allocate(BUFFER_SIZE) };
    for (;;) {
        os_unfair_lock_lock(&s->lock);
        struct task *task = s->paused ? NULL : s->pending;
        if (!task) {
            add_bytes(&s->total, w.total.bytes);
            s->total.overflow |= w.total.overflow;
            s->failed |= w.failed;
            s->active--;
            os_unfair_lock_unlock(&s->lock);
            break;
        }
        s->pending = task->next;
        os_unfair_lock_unlock(&s->lock);

        scan_directory(&w, task);
        if (w.retry) {
            os_unfair_lock_lock(&s->lock);
            s->paused = true;
            task->next = s->pending;
            s->pending = task;
            os_unfair_lock_unlock(&s->lock);
        } else if (task != w.parent) {
            free(task);
        }
    }
    release_parent(&w);
    free(w.buffer);
}

static int print_size(const char *path, struct total total, int unit)
{
    if (total.overflow) {
        warnx("%s: size overflow", path);
        return 1;
    }
    uint64_t bytes = total.bytes;
    if (unit == 'b') {
        printf("%" PRIu64 "\t%s\n", bytes, path);
    } else if (unit == 'k') {
        printf("%" PRIu64 "\t%s\n", bytes / 1024 + (bytes % 1024 != 0), path);
    } else {
        const char *suffix = "BKMGTPE";
        double value = (double)bytes;
        while (value >= 1024) {
            value /= 1024;
            suffix++;
        }
        printf("%.*f%c\t%s\n", value == (unsigned)value ? 0 : 1, value, *suffix, path);
    }
    return 0;
}

static unsigned available_jobs(unsigned requested)
{
    // The root is open already. Count free slots, including holes between
    // inherited descriptors, stopping once each worker has two slots.
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0)
        return 1;
    unsigned slots = 0;
    for (int fd = 0; fd < limit && slots < 2 * requested; fd++) {
        if (fcntl(fd, F_GETFD) < 0 && errno == EBADF)
            slots++;
    }
    return slots >= 2 ? slots / 2 : 1;
}

static int summarize(const char *path, struct options options, int unit)
{
    struct stat st;
    if (lstat(path, &st) < 0) {
        warn("%s", path);
        return 1;
    }
    if (!S_ISDIR(st.st_mode)) {
        struct total total = {0};
        add_stat(&total, &st, options.apparent);
        return print_size(path, total, unit);
    }

    struct scan s = {
        .options = options,
        .root = path,
        .rootfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW),
        .device = st.st_dev,
        .lock = OS_UNFAIR_LOCK_INIT,
        .seen_lock = OS_UNFAIR_LOCK_INIT,
        .active = 1
    };
    if (s.rootfd < 0) {
        warn("%s", path);
        return 1;
    }
    s.options.jobs = available_jobs(options.jobs);
    s.group = dispatch_group_create();
    enqueue(&s, "", "");
    run_worker(&s);
    dispatch_group_wait(s.group, DISPATCH_TIME_FOREVER);
    if (s.paused) {
        // All workers have joined. Retry only unfinished directories, once.
        s.paused = false;
        s.options.jobs = 1;
        s.active = 1;
        run_worker(&s);
    }
    dispatch_release(s.group);
    close(s.rootfd);
    free(s.seen);
    return print_size(path, s.total, unit) || s.failed;
}

static void usage(FILE *out)
{
    fprintf(out,
            "Usage: mmdu [-Ashkbx] [-j jobs] [path ...]\n"
            "  -s       Summarize each path independently (default: .)\n"
            "  -h       Human-readable sizes, base 1024 (default)\n"
            "  -k       Print sizes in KiB, rounded up\n"
            "  -b       Print sizes in bytes\n"
            "  -A       Use apparent size instead of allocated disk space\n"
            "  -x       Stay on the starting filesystem\n"
            "  -j N     Use up to N concurrent workers (1-%d, default: CPUs up to %d)\n"
            "  --help   Show this help\n", MAX_JOBS, DEFAULT_JOB_LIMIT);
}

int main(int argc, char **argv)
{
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus > DEFAULT_JOB_LIMIT)
        cpus = DEFAULT_JOB_LIMIT;
    struct options options = { .jobs = cpus < 1 ? 1 : (unsigned)cpus };
    int unit = 'h';
    static const struct option long_options[] = {
        { "help", no_argument, NULL, 1 },
        { NULL, 0, NULL, 0 }
    };
    int opt;
    while ((opt = getopt_long(argc, argv, "Ashkbxj:", long_options, NULL)) != -1) {
        switch (opt) {
        case 1: usage(stdout); return 0;
        case 'A': options.apparent = true; break;
        case 's': break;
        case 'h': case 'k': case 'b': unit = opt; break;
        case 'x': options.one_device = true; break;
        case 'j': {
            char *end;
            long jobs = strtol(optarg, &end, 10);
            if (*end || jobs < 1 || jobs > MAX_JOBS)
                errx(2, "-j expects an integer from 1 to %d", MAX_JOBS);
            options.jobs = (unsigned)jobs;
            break;
        }
        default: usage(stderr); return 2;
        }
    }

    int status = 0;
    if (optind == argc)
        status = summarize(".", options, unit);
    for (int i = optind; i < argc; i++)
        status |= summarize(argv[i], options, unit);
    if (fflush(stdout) || ferror(stdout))
        err(1, "stdout");
    return status;
}
