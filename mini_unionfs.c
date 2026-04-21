#define _GNU_SOURCE
#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 700

#define FUSE_USE_VERSION 31

#include <fuse3/fuse.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifndef NAME_MAX
#define NAME_MAX 255
#endif

struct mini_unionfs_state {
    char lower_dir[PATH_MAX];
    char upper_dir[PATH_MAX];
};

struct resolved_path {
    char fullpath[PATH_MAX];
    bool in_upper;
};

struct name_set {
    char **items;
    size_t count;
    size_t cap;
};

#define UNIONFS_DATA ((struct mini_unionfs_state *)fuse_get_context()->private_data)

static void join_real_path(const char *base, const char *path, char *out, size_t out_sz) {
    if (strcmp(path, "/") == 0) {
        snprintf(out, out_sz, "%s", base);
        return;
    }
    snprintf(out, out_sz, "%s%s", base, path);
}

static int split_parent_name(const char *path, char *parent, size_t parent_sz, char *name, size_t name_sz) {
    if (strcmp(path, "/") == 0) {
        return -EINVAL;
    }

    const char *slash = strrchr(path, '/');
    if (slash == NULL) {
        return -EINVAL;
    }

    if (slash == path) {
        snprintf(parent, parent_sz, "/");
        snprintf(name, name_sz, "%s", slash + 1);
        return (name[0] == '\0') ? -EINVAL : 0;
    }

    size_t parent_len = (size_t)(slash - path);
    if (parent_len >= parent_sz) {
        return -ENAMETOOLONG;
    }

    memcpy(parent, path, parent_len);
    parent[parent_len] = '\0';
    snprintf(name, name_sz, "%s", slash + 1);

    return (name[0] == '\0') ? -EINVAL : 0;
}

static int ensure_dir_recursive(const char *dirpath) {
    char tmp[PATH_MAX];
    size_t len;

    if (snprintf(tmp, sizeof(tmp), "%s", dirpath) >= (int)sizeof(tmp)) {
        return -ENAMETOOLONG;
    }

    len = strlen(tmp);
    if (len == 0) {
        return 0;
    }

    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (strlen(tmp) > 0 && mkdir(tmp, 0755) == -1 && errno != EEXIST) {
                return -errno;
            }
            tmp[i] = '/';
        }
    }

    if (mkdir(tmp, 0755) == -1 && errno != EEXIST) {
        return -errno;
    }

    return 0;
}

static int ensure_upper_parent_dirs(const char *path) {
    char parent[PATH_MAX];
    char name[NAME_MAX + 1];
    char upper_parent[PATH_MAX];

    int rc = split_parent_name(path, parent, sizeof(parent), name, sizeof(name));
    if (rc != 0) {
        return rc;
    }

    join_real_path(UNIONFS_DATA->upper_dir, parent, upper_parent, sizeof(upper_parent));
    return ensure_dir_recursive(upper_parent);
}

static int build_whiteout_path(const char *path, char *out, size_t out_sz) {
    char parent[PATH_MAX];
    char name[NAME_MAX + 1];
    char upper_parent[PATH_MAX];

    int rc = split_parent_name(path, parent, sizeof(parent), name, sizeof(name));
    if (rc != 0) {
        return rc;
    }

    join_real_path(UNIONFS_DATA->upper_dir, parent, upper_parent, sizeof(upper_parent));
    if (snprintf(out, out_sz, "%s/.wh.%s", upper_parent, name) >= (int)out_sz) {
        return -ENAMETOOLONG;
    }

    return 0;
}

static bool is_whiteouted(const char *path) {
    if (strcmp(path, "/") == 0) {
        return false;
    }

    char whiteout[PATH_MAX];
    if (build_whiteout_path(path, whiteout, sizeof(whiteout)) != 0) {
        return false;
    }

    return lstat(whiteout, &(struct stat){0}) == 0;
}

static int remove_whiteout_if_exists(const char *path) {
    if (strcmp(path, "/") == 0) {
        return 0;
    }

    char whiteout[PATH_MAX];
    int rc = build_whiteout_path(path, whiteout, sizeof(whiteout));
    if (rc != 0) {
        return rc;
    }

    if (unlink(whiteout) == -1 && errno != ENOENT) {
        return -errno;
    }

    return 0;
}

static int create_whiteout(const char *path) {
    char whiteout[PATH_MAX];

    int rc = ensure_upper_parent_dirs(path);
    if (rc != 0) {
        return rc;
    }

    rc = build_whiteout_path(path, whiteout, sizeof(whiteout));
    if (rc != 0) {
        return rc;
    }

    int fd = open(whiteout, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd == -1) {
        return -errno;
    }
    close(fd);

    return 0;
}

static int resolve_path(const char *path, struct resolved_path *out) {
    char upper[PATH_MAX];
    char lower[PATH_MAX];

    if (is_whiteouted(path)) {
        return -ENOENT;
    }

    join_real_path(UNIONFS_DATA->upper_dir, path, upper, sizeof(upper));
    if (lstat(upper, &(struct stat){0}) == 0) {
        snprintf(out->fullpath, sizeof(out->fullpath), "%s", upper);
        out->in_upper = true;
        return 0;
    }

    join_real_path(UNIONFS_DATA->lower_dir, path, lower, sizeof(lower));
    if (lstat(lower, &(struct stat){0}) == 0) {
        snprintf(out->fullpath, sizeof(out->fullpath), "%s", lower);
        out->in_upper = false;
        return 0;
    }

    return -ENOENT;
}

static int copy_up_file(const char *path) {
    char lower[PATH_MAX];
    char upper[PATH_MAX];
    struct stat st;

    join_real_path(UNIONFS_DATA->lower_dir, path, lower, sizeof(lower));
    join_real_path(UNIONFS_DATA->upper_dir, path, upper, sizeof(upper));

    if (lstat(upper, &(struct stat){0}) == 0) {
        return 0;
    }

    if (lstat(lower, &st) == -1) {
        return -errno;
    }

    if (!S_ISREG(st.st_mode)) {
        if (S_ISDIR(st.st_mode)) {
            return -EISDIR;
        }
        return -EACCES;
    }

    int rc = ensure_upper_parent_dirs(path);
    if (rc != 0) {
        return rc;
    }

    rc = remove_whiteout_if_exists(path);
    if (rc != 0) {
        return rc;
    }

    int src = open(lower, O_RDONLY);
    if (src == -1) {
        return -errno;
    }

    int dst = open(upper, O_CREAT | O_WRONLY | O_TRUNC, st.st_mode & 0777);
    if (dst == -1) {
        close(src);
        return -errno;
    }

    char buf[65536];
    ssize_t nread;
    while ((nread = read(src, buf, sizeof(buf))) > 0) {
        ssize_t written = 0;
        while (written < nread) {
            ssize_t n = write(dst, buf + written, (size_t)(nread - written));
            if (n == -1) {
                int err = -errno;
                close(src);
                close(dst);
                return err;
            }
            written += n;
        }
    }

    if (nread == -1) {
        int err = -errno;
        close(src);
        close(dst);
        return err;
    }

    close(src);
    close(dst);
    return 0;
}

static bool name_set_contains(const struct name_set *set, const char *name) {
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->items[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static int name_set_add(struct name_set *set, const char *name) {
    if (name_set_contains(set, name)) {
        return 0;
    }

    if (set->count == set->cap) {
        size_t new_cap = (set->cap == 0) ? 16 : set->cap * 2;
        char **new_items = realloc(set->items, new_cap * sizeof(char *));
        if (new_items == NULL) {
            return -ENOMEM;
        }
        set->items = new_items;
        set->cap = new_cap;
    }

    set->items[set->count] = strdup(name);
    if (set->items[set->count] == NULL) {
        return -ENOMEM;
    }

    set->count++;
    return 0;
}

static void name_set_free(struct name_set *set) {
    for (size_t i = 0; i < set->count; i++) {
        free(set->items[i]);
    }
    free(set->items);
    set->items = NULL;
    set->count = 0;
    set->cap = 0;
}

static int merged_dir_is_empty(const char *path, bool *is_empty) {
    char upper_path[PATH_MAX];
    char lower_path[PATH_MAX];
    struct stat st_upper;
    struct stat st_lower;
    bool has_upper = false;
    bool has_lower = false;
    struct name_set seen = {0};

    *is_empty = true;

    if (is_whiteouted(path)) {
        return -ENOENT;
    }

    join_real_path(UNIONFS_DATA->upper_dir, path, upper_path, sizeof(upper_path));
    join_real_path(UNIONFS_DATA->lower_dir, path, lower_path, sizeof(lower_path));

    if (lstat(upper_path, &st_upper) == 0) {
        if (!S_ISDIR(st_upper.st_mode)) {
            return -ENOTDIR;
        }
        has_upper = true;
    }

    if (lstat(lower_path, &st_lower) == 0) {
        if (!S_ISDIR(st_lower.st_mode)) {
            return -ENOTDIR;
        }
        has_lower = true;
    }

    if (!has_upper && !has_lower) {
        return -ENOENT;
    }

    if (has_upper) {
        DIR *dir = opendir(upper_path);
        if (dir == NULL) {
            return -errno;
        }

        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }

            if (strncmp(de->d_name, ".wh.", 4) == 0 && de->d_name[4] != '\0') {
                int rc = name_set_add(&seen, de->d_name + 4);
                if (rc != 0) {
                    closedir(dir);
                    name_set_free(&seen);
                    return rc;
                }
                continue;
            }

            int rc = name_set_add(&seen, de->d_name);
            if (rc != 0) {
                closedir(dir);
                name_set_free(&seen);
                return rc;
            }

            *is_empty = false;
            closedir(dir);
            name_set_free(&seen);
            return 0;
        }

        closedir(dir);
    }

    if (has_lower) {
        DIR *dir = opendir(lower_path);
        if (dir == NULL) {
            name_set_free(&seen);
            return -errno;
        }

        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            if (name_set_contains(&seen, de->d_name)) {
                continue;
            }

            *is_empty = false;
            closedir(dir);
            name_set_free(&seen);
            return 0;
        }

        closedir(dir);
    }

    name_set_free(&seen);
    return 0;
}

static int cleanup_whiteouts_in_upper_dir(const char *path) {
    char upper_path[PATH_MAX];
    join_real_path(UNIONFS_DATA->upper_dir, path, upper_path, sizeof(upper_path));

    DIR *dir = opendir(upper_path);
    if (dir == NULL) {
        return -errno;
    }

    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        if (strncmp(de->d_name, ".wh.", 4) != 0) {
            continue;
        }

        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", upper_path, de->d_name) >= (int)sizeof(full)) {
            closedir(dir);
            return -ENAMETOOLONG;
        }

        if (unlink(full) == -1 && errno != ENOENT) {
            int err = -errno;
            closedir(dir);
            return err;
        }
    }

    closedir(dir);
    return 0;
}

static bool is_write_open_flags(int flags) {
    int acc = flags & O_ACCMODE;
    return acc == O_WRONLY || acc == O_RDWR || (flags & O_TRUNC) || (flags & O_APPEND);
}

static int unionfs_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi) {
    (void)fi;
    struct resolved_path resolved;

    memset(stbuf, 0, sizeof(*stbuf));
    int rc = resolve_path(path, &resolved);
    if (rc != 0) {
        return rc;
    }

    if (lstat(resolved.fullpath, stbuf) == -1) {
        return -errno;
    }

    return 0;
}

static int unionfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t offset,
                           struct fuse_file_info *fi, enum fuse_readdir_flags flags) {
    (void)offset;
    (void)fi;
    (void)flags;

    struct stat st_upper;
    struct stat st_lower;
    bool has_upper = false;
    bool has_lower = false;

    if (is_whiteouted(path)) {
        return -ENOENT;
    }

    char upper_path[PATH_MAX];
    char lower_path[PATH_MAX];
    join_real_path(UNIONFS_DATA->upper_dir, path, upper_path, sizeof(upper_path));
    join_real_path(UNIONFS_DATA->lower_dir, path, lower_path, sizeof(lower_path));

    if (lstat(upper_path, &st_upper) == 0) {
        if (!S_ISDIR(st_upper.st_mode)) {
            return -ENOTDIR;
        }
        has_upper = true;
    }

    if (lstat(lower_path, &st_lower) == 0) {
        if (!S_ISDIR(st_lower.st_mode)) {
            if (!has_upper) {
                return -ENOTDIR;
            }
        } else {
            has_lower = true;
        }
    }

    if (!has_upper && !has_lower) {
        return -ENOENT;
    }

    struct name_set seen = {0};

    filler(buf, ".", NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    if (has_upper) {
        DIR *dir = opendir(upper_path);
        if (dir == NULL) {
            name_set_free(&seen);
            return -errno;
        }

        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }

            if (strncmp(de->d_name, ".wh.", 4) == 0 && de->d_name[4] != '\0') {
                int rc = name_set_add(&seen, de->d_name + 4);
                if (rc != 0) {
                    closedir(dir);
                    name_set_free(&seen);
                    return rc;
                }
                continue;
            }

            int rc = name_set_add(&seen, de->d_name);
            if (rc != 0) {
                closedir(dir);
                name_set_free(&seen);
                return rc;
            }

            if (filler(buf, de->d_name, NULL, 0, 0) != 0) {
                break;
            }
        }

        closedir(dir);
    }

    if (has_lower) {
        DIR *dir = opendir(lower_path);
        if (dir == NULL) {
            name_set_free(&seen);
            return -errno;
        }

        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            if (name_set_contains(&seen, de->d_name)) {
                continue;
            }

            int rc = name_set_add(&seen, de->d_name);
            if (rc != 0) {
                closedir(dir);
                name_set_free(&seen);
                return rc;
            }

            if (filler(buf, de->d_name, NULL, 0, 0) != 0) {
                break;
            }
        }

        closedir(dir);
    }

    name_set_free(&seen);
    return 0;
}

static int unionfs_open(const char *path, struct fuse_file_info *fi) {
    struct resolved_path resolved;
    int rc = resolve_path(path, &resolved);
    if (rc != 0) {
        return rc;
    }

    if (is_write_open_flags(fi->flags) && !resolved.in_upper) {
        rc = copy_up_file(path);
        if (rc != 0) {
            return rc;
        }
        join_real_path(UNIONFS_DATA->upper_dir, path, resolved.fullpath, sizeof(resolved.fullpath));
        resolved.in_upper = true;
    }

    int fd = open(resolved.fullpath, fi->flags);
    if (fd == -1) {
        return -errno;
    }

    fi->fh = (uint64_t)fd;
    return 0;
}

static int unionfs_release(const char *path, struct fuse_file_info *fi) {
    (void)path;
    close((int)fi->fh);
    return 0;
}

static int unionfs_read(const char *path, char *buf, size_t size, off_t offset,
                        struct fuse_file_info *fi) {
    int fd = -1;
    bool close_fd = false;

    if (fi != NULL) {
        fd = (int)fi->fh;
    } else {
        struct resolved_path resolved;
        int rc = resolve_path(path, &resolved);
        if (rc != 0) {
            return rc;
        }
        fd = open(resolved.fullpath, O_RDONLY);
        if (fd == -1) {
            return -errno;
        }
        close_fd = true;
    }

    ssize_t n = pread(fd, buf, size, offset);
    if (close_fd) {
        close(fd);
    }

    if (n == -1) {
        return -errno;
    }

    return (int)n;
}

static int unionfs_write(const char *path, const char *buf, size_t size, off_t offset,
                         struct fuse_file_info *fi) {
    int fd = -1;
    bool close_fd = false;

    if (fi != NULL) {
        fd = (int)fi->fh;
    } else {
        struct resolved_path resolved;
        int rc = resolve_path(path, &resolved);
        if (rc != 0) {
            return rc;
        }

        if (!resolved.in_upper) {
            rc = copy_up_file(path);
            if (rc != 0) {
                return rc;
            }
            join_real_path(UNIONFS_DATA->upper_dir, path, resolved.fullpath, sizeof(resolved.fullpath));
        }

        fd = open(resolved.fullpath, O_WRONLY);
        if (fd == -1) {
            return -errno;
        }
        close_fd = true;
    }

    ssize_t n = pwrite(fd, buf, size, offset);
    if (close_fd) {
        close(fd);
    }

    if (n == -1) {
        return -errno;
    }

    return (int)n;
}

static int unionfs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    char upper[PATH_MAX];
    struct resolved_path resolved;

    if (resolve_path(path, &resolved) == 0) {
        return -EEXIST;
    }

    int rc = ensure_upper_parent_dirs(path);
    if (rc != 0) {
        return rc;
    }

    rc = remove_whiteout_if_exists(path);
    if (rc != 0) {
        return rc;
    }

    join_real_path(UNIONFS_DATA->upper_dir, path, upper, sizeof(upper));

    int fd = open(upper, fi->flags | O_CREAT, mode);
    if (fd == -1) {
        return -errno;
    }

    fi->fh = (uint64_t)fd;
    return 0;
}

static int unionfs_truncate(const char *path, off_t size, struct fuse_file_info *fi) {
    (void)fi;

    struct resolved_path resolved;
    int rc = resolve_path(path, &resolved);
    if (rc != 0) {
        return rc;
    }

    if (!resolved.in_upper) {
        rc = copy_up_file(path);
        if (rc != 0) {
            return rc;
        }
        join_real_path(UNIONFS_DATA->upper_dir, path, resolved.fullpath, sizeof(resolved.fullpath));
    }

    if (truncate(resolved.fullpath, size) == -1) {
        return -errno;
    }

    return 0;
}

static int unionfs_unlink(const char *path) {
    char upper[PATH_MAX];
    char lower[PATH_MAX];
    struct stat st_upper;
    struct stat st_lower;
    bool has_upper = false;
    bool has_lower = false;

    if (is_whiteouted(path)) {
        return -ENOENT;
    }

    join_real_path(UNIONFS_DATA->upper_dir, path, upper, sizeof(upper));
    join_real_path(UNIONFS_DATA->lower_dir, path, lower, sizeof(lower));

    if (lstat(upper, &st_upper) == 0) {
        has_upper = true;
    }
    if (lstat(lower, &st_lower) == 0) {
        has_lower = true;
    }

    if (has_upper && S_ISDIR(st_upper.st_mode)) {
        return -EISDIR;
    }
    if (has_lower && S_ISDIR(st_lower.st_mode)) {
        return -EISDIR;
    }

    if (!has_upper && !has_lower) {
        return -ENOENT;
    }

    if (has_upper) {
        if (unlink(upper) == -1) {
            return -errno;
        }
    }

    if (has_lower) {
        int rc = create_whiteout(path);
        if (rc != 0) {
            return rc;
        }
    }

    return 0;
}

static int unionfs_mkdir(const char *path, mode_t mode) {
    char upper[PATH_MAX];
    struct resolved_path resolved;

    if (resolve_path(path, &resolved) == 0) {
        return -EEXIST;
    }

    int rc = ensure_upper_parent_dirs(path);
    if (rc != 0) {
        return rc;
    }

    rc = remove_whiteout_if_exists(path);
    if (rc != 0) {
        return rc;
    }

    join_real_path(UNIONFS_DATA->upper_dir, path, upper, sizeof(upper));
    if (mkdir(upper, mode) == -1) {
        return -errno;
    }

    return 0;
}

static int unionfs_rmdir(const char *path) {
    char upper[PATH_MAX];
    char lower[PATH_MAX];
    struct stat st_upper;
    struct stat st_lower;
    bool has_upper = false;
    bool has_lower = false;
    bool upper_exists = false;
    bool lower_exists = false;
    bool merged_empty = false;

    if (strcmp(path, "/") == 0) {
        return -EBUSY;
    }

    if (is_whiteouted(path)) {
        return -ENOENT;
    }

    join_real_path(UNIONFS_DATA->upper_dir, path, upper, sizeof(upper));
    join_real_path(UNIONFS_DATA->lower_dir, path, lower, sizeof(lower));

    if (lstat(upper, &st_upper) == 0) {
        upper_exists = true;
        if (S_ISDIR(st_upper.st_mode)) {
            has_upper = true;
        }
    }
    if (lstat(lower, &st_lower) == 0) {
        lower_exists = true;
        if (S_ISDIR(st_lower.st_mode)) {
            has_lower = true;
        }
    }

    if ((upper_exists && !S_ISDIR(st_upper.st_mode)) ||
        (lower_exists && !S_ISDIR(st_lower.st_mode))) {
        return -ENOTDIR;
    }

    if (!has_upper && !has_lower) {
        return -ENOENT;
    }

    int rc = merged_dir_is_empty(path, &merged_empty);
    if (rc != 0) {
        return rc;
    }
    if (!merged_empty) {
        return -ENOTEMPTY;
    }

    if (has_upper) {
        rc = cleanup_whiteouts_in_upper_dir(path);
        if (rc != 0) {
            return rc;
        }

        if (rmdir(upper) == -1) {
            return -errno;
        }
    }

    if (has_lower) {
        rc = create_whiteout(path);
        if (rc != 0) {
            return rc;
        }
    }

    return 0;
}

static const struct fuse_operations unionfs_oper = {
    .getattr = unionfs_getattr,
    .readdir = unionfs_readdir,
    .open = unionfs_open,
    .release = unionfs_release,
    .read = unionfs_read,
    .write = unionfs_write,
    .create = unionfs_create,
    .truncate = unionfs_truncate,
    .unlink = unionfs_unlink,
    .mkdir = unionfs_mkdir,
    .rmdir = unionfs_rmdir,
};

static int validate_dir_access(const char *path, int mode) {
    struct stat st;
    if (stat(path, &st) == -1) {
        return -errno;
    }
    if (!S_ISDIR(st.st_mode)) {
        return -ENOTDIR;
    }
    if (access(path, mode) == -1) {
        return -errno;
    }
    return 0;
}

int main(int argc, char *argv[]) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <lower_dir> <upper_dir> <mountpoint> [FUSE options]\n", argv[0]);
        return 1;
    }

    struct mini_unionfs_state *state = calloc(1, sizeof(*state));
    if (state == NULL) {
        perror("calloc");
        return 1;
    }

    char real_lower[PATH_MAX];
    char real_upper[PATH_MAX];

    if (realpath(argv[1], real_lower) == NULL) {
        perror("realpath(lower_dir)");
        free(state);
        return 1;
    }
    if (realpath(argv[2], real_upper) == NULL) {
        perror("realpath(upper_dir)");
        free(state);
        return 1;
    }

    int rc = validate_dir_access(real_lower, R_OK | X_OK);
    if (rc != 0) {
        fprintf(stderr, "Invalid lower_dir: %s\n", strerror(-rc));
        free(state);
        return 1;
    }

    rc = validate_dir_access(real_upper, R_OK | W_OK | X_OK);
    if (rc != 0) {
        fprintf(stderr, "Invalid upper_dir: %s\n", strerror(-rc));
        free(state);
        return 1;
    }

    snprintf(state->lower_dir, sizeof(state->lower_dir), "%s", real_lower);
    snprintf(state->upper_dir, sizeof(state->upper_dir), "%s", real_upper);

    int fuse_argc = argc - 2;
    char **fuse_argv = calloc((size_t)fuse_argc, sizeof(char *));
    if (fuse_argv == NULL) {
        perror("calloc");
        free(state);
        return 1;
    }

    fuse_argv[0] = argv[0];
    for (int i = 3; i < argc; i++) {
        fuse_argv[i - 2] = argv[i];
    }

    rc = fuse_main(fuse_argc, fuse_argv, &unionfs_oper, state);

    free(fuse_argv);
    free(state);
    return rc;
}
