#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct file {
    struct file *next;
    char *name;
    unsigned char *data;
    struct stat st;
    size_t opens;
};

/* Unlinked files stay in the table without a name until the last release. */
static struct file *files;
static struct stat root;
enum { DATA_LIMIT = 64 * 1024 * 1024, FILE_LIMIT = 4096 };
static size_t data_used;
static size_t file_count;

static struct timespec now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ts;
}

static void changed(struct stat *st)
{
    st->st_ctim = st->st_mtim = now();
}

static int filename(const char *path)
{
    if (!path || path[0] != '/') return -EINVAL;
    if (!path[1]) return -EISDIR;
    if (strchr(path + 1, '/')) return -ENOTDIR;
    if (strlen(path + 1) > NAME_MAX) return -ENAMETOOLONG;
    return 0;
}

static int lookup(const char *path, struct fuse_file_info *fi, struct file **out)
{
    if (fi && fi->fh) {
        *out = (struct file *)(uintptr_t)fi->fh;
        return 0;
    }
    int err = filename(path);
    if (err) return err;
    for (struct file *f = files; f; f = f->next) {
        if (f->name && strcmp(f->name, path + 1) == 0) {
            *out = f;
            return 0;
        }
    }
    return -ENOENT;
}

static void discard(struct file **link)
{
    struct file *f = *link;
    *link = f->next;
    data_used -= (size_t)f->st.st_size;
    file_count--;
    free(f->name);
    free(f->data);
    free(f);
}

static void collect(struct file *f)
{
    if (f->name || f->opens) return;
    struct file **link = &files;
    while (*link != f) link = &(*link)->next;
    discard(link);
}

static void *tiny_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    /* Use separate truncate requests and handle append in the write callback. */
    conn->want &= ~(FUSE_CAP_ATOMIC_O_TRUNC | FUSE_CAP_WRITEBACK_CACHE);
    cfg->hard_remove = 1;
    cfg->nullpath_ok = 1;
    root.st_mode = S_IFDIR | 0755;
    root.st_nlink = 2;
    root.st_uid = getuid();
    root.st_gid = getgid();
    changed(&root);
    root.st_atim = root.st_mtim;
    return NULL;
}

static void tiny_destroy(void *unused)
{
    (void)unused;
    while (files) discard(&files);
}

static int tiny_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    if (path && strcmp(path, "/") == 0) {
        *st = root;
        return 0;
    }
    struct file *f;
    int err = lookup(path, fi, &f);
    if (!err) *st = f->st;
    return err;
}

static int tiny_readdir(const char *path, void *buf, fuse_fill_dir_t fill,
                        off_t offset, struct fuse_file_info *fi,
                        enum fuse_readdir_flags flags)
{
    (void)offset;
    (void)fi;
    (void)flags;
    if (path && strcmp(path, "/") != 0) {
        struct file *f;
        int err = lookup(path, NULL, &f);
        return err ? err : -ENOTDIR;
    }
    /* Zero cookies select libfuse's single-call directory listing mode. */
    root.st_atim = now();
    if (fill(buf, ".", NULL, 0, 0) || fill(buf, "..", NULL, 0, 0)) return 0;
    for (struct file *f = files; f; f = f->next)
        if (f->name && fill(buf, f->name, NULL, 0, 0)) break;
    return 0;
}

static void attach(struct file *f, struct fuse_file_info *fi)
{
    fi->fh = (uintptr_t)f;
    f->opens++;
}

static int tiny_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    struct file *f;
    int err = lookup(path, NULL, &f);
    if (!err) return -EEXIST;
    if (err != -ENOENT) return err;
    if (file_count == FILE_LIMIT) return -ENOSPC;
    f = calloc(1, sizeof(*f));
    if (!f) return -ENOMEM;
    f->name = strdup(path + 1);
    if (!f->name) {
        free(f);
        return -ENOMEM;
    }
    f->st.st_mode = S_IFREG | (mode & 07777);
    f->st.st_nlink = 1;
    f->st.st_uid = fuse_get_context()->uid;
    f->st.st_gid = fuse_get_context()->gid;
    changed(&f->st);
    f->st.st_atim = f->st.st_mtim;
    f->next = files;
    files = f;
    file_count++;
    changed(&root);
    attach(f, fi);
    return 0;
}

static int tiny_open(const char *path, struct fuse_file_info *fi)
{
    struct file *f;
    int err = lookup(path, NULL, &f);
    if (!err) attach(f, fi);
    return err;
}

static int tiny_release(const char *path, struct fuse_file_info *fi)
{
    struct file *f;
    int err = lookup(path, fi, &f);
    if (err) return err;
    f->opens--;
    collect(f);
    return 0;
}

static int tiny_unlink(const char *path)
{
    struct file *f;
    int err = lookup(path, NULL, &f);
    if (err) return err;
    free(f->name);
    f->name = NULL;
    f->st.st_nlink = 0;
    f->st.st_ctim = now();
    changed(&root);
    collect(f);
    return 0;
}

static int tiny_read(const char *path, char *buf, size_t count, off_t offset,
                     struct fuse_file_info *fi)
{
    struct file *f;
    int err = lookup(path, fi, &f);
    if (err) return err;
    if (offset < 0) return -EINVAL;
    if (offset >= f->st.st_size || !count) return 0;
    size_t available = (size_t)(f->st.st_size - offset);
    if (count > available) count = available;
    if (count > INT_MAX) count = INT_MAX;
    memcpy(buf, f->data + offset, count);
    f->st.st_atim = now();
    return (int)count;
}

/* Callers validate that size fits both off_t and size_t. */
static int resize(struct file *f, size_t size)
{
    size_t old = (size_t)f->st.st_size;
    if (size == old) return 0;
    if (size > old && size - old > DATA_LIMIT - data_used) return -ENOSPC;
    if (!size) {
        free(f->data);
        f->data = NULL;
    } else {
        unsigned char *data = realloc(f->data, size);
        if (!data) return -ENOMEM;
        if (size > old) memset(data + old, 0, size - old);
        f->data = data;
    }
    f->st.st_size = (off_t)size;
    data_used = data_used - old + size;
    f->st.st_blocks = size / 512 + (size % 512 != 0);
    return 0;
}

static int tiny_write(const char *path, const char *buf, size_t count, off_t offset,
                      struct fuse_file_info *fi)
{
    struct file *f;
    int err = lookup(path, fi, &f);
    if (err) return err;
    if (offset < 0) return -EINVAL;
    if (!count) return 0;
    if (fi && (fi->flags & O_APPEND)) offset = f->st.st_size;
    uintmax_t limit = SIZE_MAX < INT64_MAX ? SIZE_MAX : INT64_MAX;
    if ((uintmax_t)offset > limit || count > limit - (uintmax_t)offset)
        return -EFBIG;
    if (count > INT_MAX) return -EOVERFLOW;
    size_t end = (size_t)offset + count;
    if (end > (size_t)f->st.st_size) {
        err = resize(f, end);
        if (err) return err;
    }
    memcpy(f->data + offset, buf, count);
    f->st.st_mode &= ~(S_ISUID | S_ISGID);
    changed(&f->st);
    return (int)count;
}

static int tiny_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
    struct file *f;
    int err = lookup(path, fi, &f);
    if (err) return err;
    if (size < 0) return -EINVAL;
    if ((uintmax_t)size > SIZE_MAX) return -EFBIG;
    err = resize(f, (size_t)size);
    if (!err) {
        f->st.st_mode &= ~(S_ISUID | S_ISGID);
        changed(&f->st);
    }
    return err;
}

static int tiny_utimens(const char *path, const struct timespec tv[2],
                        struct fuse_file_info *fi)
{
    struct stat *st = &root;
    if (!path || strcmp(path, "/") != 0) {
        struct file *f;
        int err = lookup(path, fi, &f);
        if (err) return err;
        st = &f->st;
    }
    struct timespec t = now();
    if (tv[0].tv_nsec != UTIME_OMIT)
        st->st_atim = tv[0].tv_nsec == UTIME_NOW ? t : tv[0];
    if (tv[1].tv_nsec != UTIME_OMIT)
        st->st_mtim = tv[1].tv_nsec == UTIME_NOW ? t : tv[1];
    if (tv[0].tv_nsec != UTIME_OMIT || tv[1].tv_nsec != UTIME_OMIT)
        st->st_ctim = t;
    return 0;
}

static int tiny_statfs(const char *path, struct statvfs *st)
{
    (void)path;
    *st = (struct statvfs){0};
    st->f_bsize = 4096;
    st->f_frsize = 1; /* File buffers are charged byte by byte. */
    st->f_blocks = DATA_LIMIT;
    st->f_bfree = st->f_bavail = DATA_LIMIT - data_used;
    st->f_files = FILE_LIMIT + 1; /* Include the root inode. */
    st->f_ffree = st->f_favail = FILE_LIMIT - file_count;
    st->f_namemax = NAME_MAX;
    return 0;
}

static const struct fuse_operations ops = {
    .init = tiny_init, .destroy = tiny_destroy, .getattr = tiny_getattr,
    .readdir = tiny_readdir, .create = tiny_create, .open = tiny_open,
    .read = tiny_read, .write = tiny_write, .truncate = tiny_truncate,
    .release = tiny_release, .unlink = tiny_unlink, .utimens = tiny_utimens,
    .statfs = tiny_statfs
};

int main(int argc, char **argv)
{
    struct fuse_args args = FUSE_ARGS_INIT(0, NULL);
    int status = 1;
    if (fuse_opt_add_arg(&args, argv[0]) ||
        fuse_opt_add_arg(&args, "-s") ||
        fuse_opt_add_arg(&args, "-odefault_permissions"))
        goto done;
    for (int i = 1; i < argc; ++i)
        if (fuse_opt_add_arg(&args, argv[i])) goto done;
    status = fuse_main(args.argc, args.argv, &ops, NULL);
done:
    fuse_opt_free_args(&args);
    return status;
}
