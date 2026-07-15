#define _GNU_SOURCE
#define FUSE_USE_VERSION 31

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define NOB_IMPLEMENTATION
#include "nob.h"

String_Builder destination = {0};
String_Builder destination_local = {0};
String_Builder source = {0};
String_Builder Temp = {0};
String_Builder Temp2 = {0};
static const char *proxy_loc = ".proxy/";
char cwd[PATH_MAX] = {0};

/* replace '/' with '_' */
static int get_flat_path(const char *fuse_path, char local_path[PATH_MAX]) {
  char flat_name[PATH_MAX];
  int i = 0;
  for (const char *c = fuse_path; *c != '\0' && i < PATH_MAX - 1; c++) {
    if (*c == '/') {
      flat_name[i++] = '_';
    } else {
      flat_name[i++] = *c;
    }
  }
  flat_name[i] = '\0';

  int length = snprintf(local_path, PATH_MAX, "%s/%s/%s", cwd, destination_local.items, flat_name);
  return length < 0 || length >= PATH_MAX ? -ENAMETOOLONG : 0;
}

/* Resolve path in the original FUSE source folder */
static int get_real_path_source(const char *fuse_path, char real_path[PATH_MAX]) {
  int length = snprintf(real_path, PATH_MAX, "%s%s", source.items, fuse_path);
  return length < 0 || length >= PATH_MAX ? -ENAMETOOLONG : 0;
}

/* Combined Resolver: checks local clone first, falls back to source */
static int get_real_path(const char *fuse_path, char real_path[PATH_MAX]) {
  char local_path[PATH_MAX];
  int res = get_flat_path(fuse_path, local_path);

  if (res == 0 && access(local_path, F_OK) == 0) {
    strncpy(real_path, local_path, PATH_MAX);
    return 0;
  }

  return get_real_path_source(fuse_path, real_path);
}

/* Ensures a file is copied to the local clone before destructive actions */
static int ensure_local(const char *fuse_path, char local_path[PATH_MAX]) {
  int res = get_flat_path(fuse_path, local_path);
  if (res != 0) return res;

  // If it doesn't exist locally, copy it from source
  if (access(local_path, F_OK) != 0) {
    char src_path[PATH_MAX];
    res = get_real_path_source(fuse_path, src_path);
    if (res != 0) return res;

    if (access(src_path, F_OK) == 0) {
      printf("CoW: Copying %s -> %s\n", src_path, local_path);
      if (!copy_file(src_path, local_path)) {
        return -EIO;
      }
    }
  }
  return 0;
}

static int pass_getattr(const char *path, struct stat *stbuf,
                        struct fuse_file_info *fi) {
  (void)fi;
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return lstat(real_path, stbuf) == -1 ? -errno : 0;
}

static int pass_readlink(const char *path, char *buf, size_t size) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  if (size == 0)
    return -EINVAL;

  ssize_t length = readlink(real_path, buf, size - 1);
  if (length == -1)
    return -errno;
  buf[length] = '\0';
  return 0;
}

static int pass_mknod(const char *path, mode_t mode, dev_t rdev) {
  char real_path[PATH_MAX];
  int result = get_flat_path(path, real_path);
  if (result != 0)
    return result;
  if (S_ISREG(mode)) {
    int fd = open(real_path, O_CREAT | O_EXCL | O_WRONLY, mode);
    if (fd == -1)
      return -errno;
    if (close(fd) == -1)
      return -errno;
    return 0;
  }
  return mknod(real_path, mode, rdev) == -1 ? -errno : 0;
}

static int pass_mkdir(const char *path, mode_t mode) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return mkdir(real_path, mode) == -1 ? -errno : 0;
}

static int pass_unlink(const char *path) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return unlink(real_path) == -1 ? -errno : 0;
}

static int pass_rmdir(const char *path) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return rmdir(real_path) == -1 ? -errno : 0;
}

static int pass_symlink(const char *from, const char *to) {
  char real_to[PATH_MAX];
  int result = get_real_path(to, real_to);
  if (result != 0)
    return result;
  return symlink(from, real_to) == -1 ? -errno : 0;
}

static int pass_rename(const char *from, const char *to, unsigned int flags) {
  if (flags != 0)
    return -EINVAL;
  char real_from[PATH_MAX], real_to[PATH_MAX];
  int result = get_real_path(from, real_from);
  if (result != 0 || (result = get_real_path(to, real_to)) != 0)
    return result;
  return rename(real_from, real_to) == -1 ? -errno : 0;
}

static int pass_link(const char *from, const char *to) {
  char real_from[PATH_MAX], real_to[PATH_MAX];
  int result = get_real_path(from, real_from);
  if (result != 0 || (result = get_real_path(to, real_to)) != 0)
    return result;
  return link(real_from, real_to) == -1 ? -errno : 0;
}

static int pass_chmod(const char *path, mode_t mode,
                      struct fuse_file_info *fi) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return fi ? (fchmod(fi->fh, mode) == -1 ? -errno : 0)
            : (chmod(real_path, mode) == -1 ? -errno : 0);
}

static int pass_chown(const char *path, uid_t uid, gid_t gid,
                      struct fuse_file_info *fi) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return fi ? (fchown(fi->fh, uid, gid) == -1 ? -errno : 0)
            : (lchown(real_path, uid, gid) == -1 ? -errno : 0);
}

static int pass_truncate(const char *path, off_t size,
                         struct fuse_file_info *fi) {
  char real_path[PATH_MAX];
  int result;
  if (fi) {
    return ftruncate(fi->fh, size) == -1 ? -errno : 0;
  } else {
    // Truncating a path requires Copy-on-Write first so we modify local clone
    result = ensure_local(path, real_path);
    if (result != 0) return result;
    return truncate(real_path, size) == -1 ? -errno : 0;
  }
}

static int pass_utimens(const char *path, const struct timespec times[2],
                        struct fuse_file_info *fi) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return fi ? (futimens(fi->fh, times) == -1 ? -errno : 0)
            : (utimensat(AT_FDCWD, real_path, times, AT_SYMLINK_NOFOLLOW) == -1
                   ? -errno
                   : 0);
}

static int pass_open(const char *path, struct fuse_file_info *fi) {
  char real_path[PATH_MAX];
  int result;

  // Trigger copy-on-write IMMEDIATELY if opened with write intent
  int access_mode = fi->flags & O_ACCMODE;
  if (access_mode == O_WRONLY || access_mode == O_RDWR) {
    result = ensure_local(path, real_path);
  } else {
    result = get_real_path(path, real_path);
  }

  if (result != 0)
    return result;

  int fd = open(real_path, fi->flags);
  if (fd == -1)
    return -errno;
  fi->fh = (uint64_t)fd;
  return 0;
}

static int pass_create(const char *path, mode_t mode,
                       struct fuse_file_info *fi) {
  char real_path[PATH_MAX];
  int result = get_flat_path(path, real_path);
  if (result != 0)
    return result;
  int fd = open(real_path, fi->flags | O_CREAT, mode);
  if (fd == -1)
    return -errno;
  fi->fh = (uint64_t)fd;
  return 0;
}

static int pass_read(const char *path, char *buf, size_t size, off_t offset,
                     struct fuse_file_info *fi) {
  (void)path;
  ssize_t result = pread((int)fi->fh, buf, size, offset);
  return result == -1 ? -errno : (int)result;
}

static int pass_write(const char *path, const char *buf, size_t size,
                      off_t offset, struct fuse_file_info *fi) {
  (void)path;
  // File descriptor fi->fh already safely targets the local clone!
  ssize_t result = pwrite((int)fi->fh, buf, size, offset);
  return result == -1 ? -errno : (int)result;
}

static int pass_statfs(const char *path, struct statvfs *stbuf) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return statvfs(real_path, stbuf) == -1 ? -errno : 0;
}

static int pass_release(const char *path, struct fuse_file_info *fi) {
  (void)path;
  return close((int)fi->fh) == -1 ? -errno : 0;
}

static int pass_flush(const char *path, struct fuse_file_info *fi) {
  (void)path;
  int fd = dup((int)fi->fh);
  if (fd == -1)
    return -errno;
  return close(fd) == -1 ? -errno : 0;
}

static int pass_fsync(const char *path, int datasync,
                      struct fuse_file_info *fi) {
  (void)path;
  int result = datasync ? fdatasync((int)fi->fh) : fsync((int)fi->fh);
  return result == -1 ? -errno : 0;
}

static int pass_opendir(const char *path, struct fuse_file_info *fi) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  DIR *dir = opendir(real_path);
  if (dir == NULL)
    return -errno;
  fi->fh = (uint64_t)(uintptr_t)dir;
  return 0;
}

static int pass_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                        off_t offset, struct fuse_file_info *fi,
                        enum fuse_readdir_flags flags) {
  (void)path;
  (void)flags;
  DIR *dir = (DIR *)(uintptr_t)fi->fh;
  if (dir == NULL)
    return -EBADF;
  if (offset != 0)
    seekdir(dir, offset);

  errno = 0;
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    struct stat st = {0};
    st.st_ino = entry->d_ino;
    st.st_mode = entry->d_type << 12;
    off_t next = telldir(dir);
    if (filler(buf, entry->d_name, &st, next, 0) != 0)
      break;
  }
  return errno == 0 ? 0 : -errno;
}

static int pass_releasedir(const char *path, struct fuse_file_info *fi) {
  (void)path;
  return closedir((DIR *)(uintptr_t)fi->fh) == -1 ? -errno : 0;
}

static int pass_fsyncdir(const char *path, int datasync,
                         struct fuse_file_info *fi) {
  (void)path;
  int fd = dirfd((DIR *)(uintptr_t)fi->fh);
  if (fd == -1)
    return -errno;
  int result = datasync ? fdatasync(fd) : fsync(fd);
  return result == -1 ? -errno : 0;
}

static int pass_access(const char *path, int mask) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return access(real_path, mask) == -1 ? -errno : 0;
}

static int pass_setxattr(const char *path, const char *name, const char *value,
                         size_t size, int flags) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return lsetxattr(real_path, name, value, size, flags) == -1 ? -errno : 0;
}

static int pass_getxattr(const char *path, const char *name, char *value,
                         size_t size) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  ssize_t length = lgetxattr(real_path, name, value, size);
  return length == -1 ? -errno : (int)length;
}

static int pass_listxattr(const char *path, char *list, size_t size) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  ssize_t length = llistxattr(real_path, list, size);
  return length == -1 ? -errno : (int)length;
}

static int pass_removexattr(const char *path, const char *name) {
  char real_path[PATH_MAX];
  int result = get_real_path(path, real_path);
  if (result != 0)
    return result;
  return lremovexattr(real_path, name) == -1 ? -errno : 0;
}

static int pass_lock(const char *path, struct fuse_file_info *fi, int cmd,
                     struct flock *lock) {
  (void)path;
  return fcntl((int)fi->fh, cmd, lock) == -1 ? -errno : 0;
}

static int pass_flock(const char *path, struct fuse_file_info *fi,
                      int operation) {
  (void)path;
  return flock((int)fi->fh, operation) == -1 ? -errno : 0;
}

static int pass_fallocate(const char *path, int mode, off_t offset,
                          off_t length, struct fuse_file_info *fi) {
  (void)path;
  return fallocate((int)fi->fh, mode, offset, length) == -1 ? -errno : 0;
}

static ssize_t pass_copy_file_range(const char *path_in,
                                    struct fuse_file_info *fi_in,
                                    off_t offset_in, const char *path_out,
                                    struct fuse_file_info *fi_out,
                                    off_t offset_out, size_t size, int flags) {
  (void)path_in;
  (void)path_out;
  ssize_t result = copy_file_range((int)fi_in->fh, &offset_in, (int)fi_out->fh,
                                   &offset_out, size, flags);
  return result == -1 ? -errno : result;
}

static off_t pass_lseek(const char *path, off_t offset, int whence,
                        struct fuse_file_info *fi) {
  (void)path;
  off_t result = lseek((int)fi->fh, offset, whence);
  return result == -1 ? -errno : result;
}

static const struct fuse_operations pass_oper = {
    .getattr = pass_getattr,
    .readlink = pass_readlink,
    .mknod = pass_mknod,
    .mkdir = pass_mkdir,
    .unlink = pass_unlink,
    .rmdir = pass_rmdir,
    .symlink = pass_symlink,
    .rename = pass_rename,
    .link = pass_link,
    .chmod = pass_chmod,
    .chown = pass_chown,
    .truncate = pass_truncate,
    .utimens = pass_utimens,
    .open = pass_open,
    .create = pass_create,
    .read = pass_read,
    .write = pass_write,
    .statfs = pass_statfs,
    .release = pass_release,
    .flush = pass_flush,
    .fsync = pass_fsync,
    .opendir = pass_opendir,
    .readdir = pass_readdir,
    .releasedir = pass_releasedir,
    .fsyncdir = pass_fsyncdir,
    .access = pass_access,
    .setxattr = pass_setxattr,
    .getxattr = pass_getxattr,
    .listxattr = pass_listxattr,
    .removexattr = pass_removexattr,
    .lock = pass_lock,
    .flock = pass_flock,
    .fallocate = pass_fallocate,
    .copy_file_range = pass_copy_file_range,
    .lseek = pass_lseek,
};

int main(int argc, char *argv[]) {
  if (argc < 3) {
    fprintf(stderr, "usage: %s <source-dir> <name> [FUSE options] \n", argv[0]);
    return 2;
  }

  sb_append_cstr(&destination, proxy_loc);
  sb_append_null(&destination);
  nob_mkdir_if_not_exists(destination.items);
  destination.count--;
  sb_append_cstr(&destination, argv[2]);
  sb_append_null(&destination);
  nob_mkdir_if_not_exists(destination.items);

  sb_append_cstr(&destination_local, proxy_loc);
  sb_append_cstr(&destination_local, argv[2]);
  sb_append_cstr(&destination_local, "_local");
  sb_append_null(&destination_local);
  nob_mkdir_if_not_exists(destination_local.items);

  sb_append_cstr(&source, argv[1]);
  sb_append_null(&source);

  if (getcwd(cwd, sizeof(cwd)) == NULL) {
    perror("getcwd() error");
    return 1;
  }

  argv[1] = "-f";
  argv[2] = destination.items;

  return fuse_main(argc, argv, &pass_oper, NULL);
}
