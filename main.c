#define FUSE_USE_VERSION 31

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define PATH_MAX_COMBINED (PATH_MAX * 2)
#define PATH_MAX_BUF (PATH_MAX_COMBINED + 16)
#define PATH_MAX_LARGE (PATH_MAX * 4)

#define FLAT_SEPARATOR '\x1F'

static char g_source_path[PATH_MAX];
static char g_local_path[PATH_MAX];

/* FIX: Global counter to avoid expensive tombstone checks when none exist */
static int g_tombstone_count = 0;

/* -------------------------------------------------------------------------- */
/*                               Helper Functions                            */
/* -------------------------------------------------------------------------- */

static int ends_with(const char *str, const char *suffix) {
  size_t s = strlen(str), t = strlen(suffix);
  return s >= t && strcmp(str + s - t, suffix) == 0;
}

static int path_exists(const char *path) {
  struct stat st;
  return lstat(path, &st) == 0;
}

static void get_local_path_with_suffix(const char *fuse_path,
                                       const char *suffix, char *out_path,
                                       size_t out_size) {
  char flat_name[PATH_MAX];
  size_t i = 0;
  const char *p = (fuse_path[0] == '/') ? fuse_path + 1 : fuse_path;

  size_t len = strlen(p);
  while (len > 0 && p[len - 1] == '/') {
    len--;
  }

  if (len == 0) {
    snprintf(out_path, out_size, "%s%s", g_local_path, suffix);
    return;
  }

  while (len > 0 && i < PATH_MAX - 1) {
    if (*p == '/') {
      flat_name[i++] = FLAT_SEPARATOR;
      while (len > 1 && *(p + 1) == '/') {
        p++;
        len--;
      }
    } else {
      flat_name[i++] = *p;
    }
    p++;
    len--;
  }
  flat_name[i] = '\0';

  snprintf(out_path, out_size, "%s/%s%s", g_local_path, flat_name, suffix);
}

static void get_flat_local_path(const char *fuse_path, char *out_path) {
  get_local_path_with_suffix(fuse_path, "", out_path, PATH_MAX_BUF);
}

static void get_source_path(const char *fuse_path, char *out_path) {
  snprintf(out_path, PATH_MAX_COMBINED, "%s%s", g_source_path, fuse_path);
}

static int is_exact_tombstoned(const char *fuse_path) {
  char tomb_path[PATH_MAX_BUF];
  get_local_path_with_suffix(fuse_path, ".deleted", tomb_path,
                             sizeof(tomb_path));
  return path_exists(tomb_path);
}

static int is_tombstoned(const char *fuse_path) {
  /* FIX: Instant return if no tombstones exist in the overlay */
  if (g_tombstone_count == 0)
    return 0;

  if (is_exact_tombstoned(fuse_path))
    return 1;

  char path_buf[PATH_MAX];
  strncpy(path_buf, fuse_path, sizeof(path_buf) - 1);
  path_buf[sizeof(path_buf) - 1] = '\0';

  char *slash;
  while ((slash = strrchr(path_buf, '/')) != NULL) {
    *slash = '\0';
    if (is_exact_tombstoned(path_buf))
      return 1;
    if (path_buf[0] == '\0')
      break; /* Reached root */
  }
  return 0;
}

static int create_tombstone(const char *fuse_path) {
  char tomb_path[PATH_MAX_BUF];
  get_local_path_with_suffix(fuse_path, ".deleted", tomb_path,
                             sizeof(tomb_path));
  int fd = open(tomb_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
  if (fd < 0)
    return -errno;
  close(fd);
  g_tombstone_count++;
  return 0;
}

static void remove_tombstone(const char *fuse_path) {
  char tomb_path[PATH_MAX_BUF];
  get_local_path_with_suffix(fuse_path, ".deleted", tomb_path,
                             sizeof(tomb_path));
  if (unlink(tomb_path) == 0) {
    if (g_tombstone_count > 0)
      g_tombstone_count--;
  }
}

static int copy_file(const char *src, const char *dst, mode_t mode) {
  int sfd = open(src, O_RDONLY);
  if (sfd < 0)
    return -errno;

  int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (dfd < 0) {
    int e = -errno;
    close(sfd);
    return e;
  }

  /* FIX: Increased buffer size to 64KB for faster CoW copies */
  char buf[65536];
  ssize_t n;
  while ((n = read(sfd, buf, sizeof(buf))) > 0) {
    ssize_t off = 0;
    while (off < n) {
      ssize_t w = write(dfd, buf + off, n - off);
      if (w < 0) {
        int e = -errno;
        close(sfd);
        close(dfd);
        unlink(dst);
        return e;
      }
      off += w;
    }
  }
  if (n < 0) {
    int e = -errno;
    close(sfd);
    close(dfd);
    unlink(dst);
    return e;
  }

  close(sfd);
  close(dfd);
  return 0;
}

static int is_directory(const char *fuse_path) {
  struct stat st;
  char local_path[PATH_MAX_BUF];
  get_flat_local_path(fuse_path, local_path);
  if (lstat(local_path, &st) == 0 && S_ISDIR(st.st_mode))
    return 1;

  char dir_marker[PATH_MAX_BUF];
  get_local_path_with_suffix(fuse_path, ".dir", dir_marker, sizeof(dir_marker));
  if (path_exists(dir_marker))
    return 1;

  char src_path[PATH_MAX_COMBINED];
  get_source_path(fuse_path, src_path);
  if (lstat(src_path, &st) == 0 && S_ISDIR(st.st_mode))
    return 1;

  return 0;
}

static int ensure_local(const char *fuse_path, char *out_local_path) {
  get_flat_local_path(fuse_path, out_local_path);

  if (path_exists(out_local_path))
    return 0;

  char dir_marker[PATH_MAX_BUF];
  get_local_path_with_suffix(fuse_path, ".dir", dir_marker, sizeof(dir_marker));
  if (path_exists(dir_marker)) {
    get_local_path_with_suffix(fuse_path, ".dir", out_local_path, PATH_MAX_BUF);
    return 0;
  }

  if (is_tombstoned(fuse_path))
    return -ENOENT;

  char src_path[PATH_MAX_COMBINED];
  get_source_path(fuse_path, src_path);

  struct stat st;
  if (lstat(src_path, &st) < 0)
    return -errno;

  if (S_ISREG(st.st_mode)) {
    return copy_file(src_path, out_local_path, st.st_mode & 0777);
  } else if (S_ISLNK(st.st_mode)) {
    char target[PATH_MAX];
    ssize_t len = readlink(src_path, target, sizeof(target) - 1);
    if (len < 0)
      return -errno;
    target[len] = '\0';
    if (symlink(target, out_local_path) < 0)
      return -errno;
  } else if (S_ISDIR(st.st_mode)) {
    int fd = open(dir_marker, O_CREAT | O_WRONLY | O_TRUNC, st.st_mode);
    if (fd < 0)
      return -errno;
    close(fd);
    get_local_path_with_suffix(fuse_path, ".dir", out_local_path, PATH_MAX_BUF);
  }

  return 0;
}

static int get_real_path(const char *fuse_path, char *out_path) {
  if (is_tombstoned(fuse_path))
    return -ENOENT;

  get_flat_local_path(fuse_path, out_path);
  if (path_exists(out_path))
    return 0;

  char dir_marker[PATH_MAX_BUF];
  get_local_path_with_suffix(fuse_path, ".dir", dir_marker, sizeof(dir_marker));
  if (path_exists(dir_marker)) {
    get_local_path_with_suffix(fuse_path, ".dir", out_path, PATH_MAX_BUF);
    return 0;
  }

  get_source_path(fuse_path, out_path);
  if (path_exists(out_path))
    return 0;

  return -ENOENT;
}

/* -------------------------------------------------------------------------- */
/*                               FUSE Callbacks                              */
/* -------------------------------------------------------------------------- */

static int cow_getattr(const char *path, struct stat *stbuf,
                       struct fuse_file_info *fi) {
  (void)fi;
  if (is_tombstoned(path))
    return -ENOENT;

  char local_path[PATH_MAX_BUF];
  get_flat_local_path(path, local_path);

  if (lstat(local_path, stbuf) == 0)
    return 0;

  char dir_marker[PATH_MAX_BUF];
  get_local_path_with_suffix(path, ".dir", dir_marker, sizeof(dir_marker));
  if (lstat(dir_marker, stbuf) == 0) {
    stbuf->st_mode = S_IFDIR | (stbuf->st_mode & 0777);
    stbuf->st_size = 0;
    stbuf->st_nlink = 2;
    return 0;
  }

  char src_path[PATH_MAX_COMBINED];
  get_source_path(path, src_path);
  if (lstat(src_path, stbuf) == 0)
    return 0;

  return -ENOENT;
}

static int cow_opendir(const char *path, struct fuse_file_info *fi) {
  (void)fi;
  if (is_tombstoned(path))
    return -ENOENT;
  if (!is_directory(path))
    return -ENOTDIR;
  return 0;
}

static int cow_releasedir(const char *path, struct fuse_file_info *fi) {
  (void)path;
  (void)fi;
  return 0;
}

static int cow_open(const char *path, struct fuse_file_info *fi) {
  if (is_directory(path)) {
    if ((fi->flags & O_ACCMODE) != O_RDONLY)
      return -EISDIR;

    char real_path[PATH_MAX_BUF];
    int res = get_real_path(path, real_path);
    if (res < 0)
      return res;

    int fd = open(real_path, fi->flags);
    if (fd < 0)
      return -errno;
    fi->fh = fd;
    return 0;
  }

  if ((fi->flags & O_ACCMODE) != O_RDONLY) {
    if (is_tombstoned(path))
      return -ENOENT;

    char local_path[PATH_MAX_BUF];
    get_flat_local_path(path, local_path);

    /* FIX: If O_TRUNC is set, don't copy original file; just create empty
     * locally */
    if (fi->flags & O_TRUNC) {
      int fd = open(local_path, fi->flags | O_CREAT, 0644);
      if (fd < 0)
        return -errno;
      fi->fh = fd;
      return 0;
    }

    int res = ensure_local(path, local_path);
    if (res < 0)
      return res;

    int fd = open(local_path, fi->flags);
    if (fd < 0)
      return -errno;
    fi->fh = fd;
    return 0;
  }

  char real_path[PATH_MAX_BUF];
  int res = get_real_path(path, real_path);
  if (res < 0)
    return res;

  int fd = open(real_path, fi->flags);
  if (fd < 0)
    return -errno;
  fi->fh = fd;
  return 0;
}

static int cow_symlink(const char *to, const char *from) {
  if (is_exact_tombstoned(from))
    remove_tombstone(from);
  else if (is_tombstoned(from))
    return -ENOENT;

  char local_from[PATH_MAX_BUF];
  get_flat_local_path(from, local_from);

  if (symlink(to, local_from) < 0)
    return -errno;
  return 0;
}

static int cow_readlink(const char *path, char *buf, size_t size) {
  if (size == 0)
    return -EINVAL;

  char real_path[PATH_MAX_BUF];
  int res = get_real_path(path, real_path);
  if (res < 0)
    return res;

  ssize_t len = readlink(real_path, buf, size - 1);
  if (len < 0)
    return -errno;
  buf[len] = '\0';
  return 0;
}

static int cow_link(const char *from, const char *to) {
  if (is_tombstoned(from))
    return -ENOENT;
  if (is_directory(from))
    return -EPERM;

  char local_from[PATH_MAX_BUF];
  int res = ensure_local(from, local_from);
  if (res < 0)
    return res;

  if (is_exact_tombstoned(to))
    remove_tombstone(to);
  else if (is_tombstoned(to))
    return -ENOENT;

  char local_to[PATH_MAX_BUF];
  get_flat_local_path(to, local_to);

  if (link(local_from, local_to) < 0)
    return -errno;
  return 0;
}

static int cow_read(const char *path, char *buf, size_t size, off_t offset,
                    struct fuse_file_info *fi) {
  (void)path;
  ssize_t res = pread(fi->fh, buf, size, offset);
  return res < 0 ? -errno : res;
}

static int cow_write(const char *path, const char *buf, size_t size,
                     off_t offset, struct fuse_file_info *fi) {
  (void)path;
  ssize_t res = pwrite(fi->fh, buf, size, offset);
  return res < 0 ? -errno : res;
}

static int cow_flush(const char *path, struct fuse_file_info *fi) {
  (void)path;
  if (fsync(fi->fh) < 0)
    return -errno;
  return 0;
}

static int cow_fsync(const char *path, int isdatasync,
                     struct fuse_file_info *fi) {
  (void)path;
  (void)isdatasync;
  if (fsync(fi->fh) < 0)
    return -errno;
  return 0;
}

static int cow_release(const char *path, struct fuse_file_info *fi) {
  (void)path;
  close(fi->fh);
  return 0;
}

static int cow_mkdir(const char *path, mode_t mode) {
  if (is_exact_tombstoned(path))
    remove_tombstone(path);
  else if (is_tombstoned(path))
    return -ENOENT;

  char marker_path[PATH_MAX_BUF];
  get_local_path_with_suffix(path, ".dir", marker_path, sizeof(marker_path));

  int fd = open(marker_path, O_CREAT | O_WRONLY | O_TRUNC, mode);
  if (fd < 0)
    return -errno;
  close(fd);
  return 0;
}

static int cow_create(const char *path, mode_t mode,
                      struct fuse_file_info *fi) {
  if (is_exact_tombstoned(path))
    remove_tombstone(path);
  else if (is_tombstoned(path))
    return -ENOENT;

  if (is_directory(path))
    return -EISDIR;

  char local_path[PATH_MAX_BUF];
  get_flat_local_path(path, local_path);

  int fd = open(local_path, fi->flags | O_CREAT, mode);
  if (fd < 0)
    return -errno;
  fi->fh = fd;
  return 0;
}

static int cow_chmod(const char *path, mode_t mode, struct fuse_file_info *fi) {
  (void)fi;
  char local_path[PATH_MAX_BUF];
  int res = ensure_local(path, local_path);
  if (res < 0)
    return res;
  if (chmod(local_path, mode) < 0)
    return -errno;
  return 0;
}

static int cow_chown(const char *path, uid_t uid, gid_t gid,
                     struct fuse_file_info *fi) {
  (void)fi;
  char local_path[PATH_MAX_BUF];
  int res = ensure_local(path, local_path);
  if (res < 0)
    return res;
  if (chown(local_path, uid, gid) < 0)
    return -errno;
  return 0;
}

static int cow_utimens(const char *path, const struct timespec tv[2],
                       struct fuse_file_info *fi) {
  (void)fi;
  char local_path[PATH_MAX_BUF];
  int res = ensure_local(path, local_path);
  if (res < 0)
    return res;
  if (utimensat(AT_FDCWD, local_path, tv, 0) < 0)
    return -errno;
  return 0;
}

static int cow_truncate(const char *path, off_t size,
                        struct fuse_file_info *fi) {
  (void)fi;
  if (is_directory(path))
    return -EISDIR;
  char local_path[PATH_MAX_BUF];
  int res = ensure_local(path, local_path);
  if (res < 0)
    return res;
  if (truncate(local_path, size) < 0)
    return -errno;
  return 0;
}

static int cow_unlink(const char *path) {
  char local_path[PATH_MAX_BUF];
  get_flat_local_path(path, local_path);
  unlink(local_path);
  return create_tombstone(path);
}

static int cow_rmdir(const char *path) {
  char dir_marker[PATH_MAX_BUF];
  get_local_path_with_suffix(path, ".dir", dir_marker, sizeof(dir_marker));
  unlink(dir_marker);

  return create_tombstone(path);
}

static int materialize_tree(const char *fuse_path) {
  if (is_tombstoned(fuse_path))
    return 0;

  char src_path[PATH_MAX_COMBINED];
  get_source_path(fuse_path, src_path);

  struct stat st;
  if (lstat(src_path, &st) < 0)
    return -errno;

  if (S_ISDIR(st.st_mode)) {
    char marker[PATH_MAX_BUF];
    get_local_path_with_suffix(fuse_path, ".dir", marker, sizeof(marker));
    if (!path_exists(marker)) {
      int fd = open(marker, O_CREAT | O_WRONLY | O_TRUNC, st.st_mode & 0777);
      if (fd < 0)
        return -errno;
      close(fd);
    }

    DIR *d = opendir(src_path);
    if (!d)
      return -errno;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
      if (entry->d_name[0] == '.')
        continue;
      char child[PATH_MAX_COMBINED];
      if (strcmp(fuse_path, "/") == 0)
        snprintf(child, sizeof(child), "/%s", entry->d_name);
      else
        snprintf(child, sizeof(child), "%s/%s", fuse_path, entry->d_name);
      int res = materialize_tree(child);
      if (res < 0 && res != -ENOENT) {
        closedir(d);
        return res;
      }
    }
    closedir(d);
    return 0;
  }

  char local[PATH_MAX_BUF];
  int res = ensure_local(fuse_path, local);
  if (res < 0 && res != -ENOENT)
    return res;
  return 0;
}

static int cow_rename(const char *from, const char *to, unsigned int flags) {
  if (flags)
    return -EINVAL;
  if (is_tombstoned(from))
    return -ENOENT;

  {
    char parent[PATH_MAX];
    strncpy(parent, to, sizeof(parent) - 1);
    parent[sizeof(parent) - 1] = '\0';
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
      *slash = '\0';
      if (is_tombstoned(parent))
        return -ENOENT;
    }
  }

  char local_from[PATH_MAX_BUF];
  char local_to[PATH_MAX_BUF];
  get_flat_local_path(from, local_from);
  get_flat_local_path(to, local_to);

  char marker_from[PATH_MAX_BUF];
  char marker_to[PATH_MAX_BUF];
  get_local_path_with_suffix(from, ".dir", marker_from, sizeof(marker_from));
  get_local_path_with_suffix(to, ".dir", marker_to, sizeof(marker_to));

  int is_dir = is_directory(from);
  int res = 0;

  if (is_dir) {
    char src_from[PATH_MAX_COMBINED];
    get_source_path(from, src_from);
    if (path_exists(src_from)) {
      res = materialize_tree(from);
      if (res < 0)
        return res;
    }

    if (rename(marker_from, marker_to) < 0)
      return -errno;

    DIR *dir = opendir(g_local_path);
    if (dir) {
      struct dirent *entry;
      char f_clean_buf[PATH_MAX];
      char t_clean_buf[PATH_MAX];

      const char *f_clean = (from[0] == '/') ? from + 1 : from;
      const char *t_clean = (to[0] == '/') ? to + 1 : to;

      snprintf(f_clean_buf, sizeof(f_clean_buf), "%s", f_clean);
      snprintf(t_clean_buf, sizeof(t_clean_buf), "%s", t_clean);
      size_t len = strlen(f_clean_buf);
      while (len > 0 && f_clean_buf[len - 1] == '/') {
        f_clean_buf[len - 1] = '\0';
        len--;
      }
      len = strlen(t_clean_buf);
      while (len > 0 && t_clean_buf[len - 1] == '/') {
        t_clean_buf[len - 1] = '\0';
        len--;
      }

      char flat_from[PATH_MAX];
      char flat_to[PATH_MAX];
      size_t i = 0;
      const char *p = f_clean_buf;
      while (*p && i < PATH_MAX - 1) {
        flat_from[i++] = (*p == '/') ? FLAT_SEPARATOR : *p;
        p++;
      }
      flat_from[i] = '\0';

      i = 0;
      p = t_clean_buf;
      while (*p && i < PATH_MAX - 1) {
        flat_to[i++] = (*p == '/') ? FLAT_SEPARATOR : *p;
        p++;
      }
      flat_to[i] = '\0';

      char prefix_from[PATH_MAX_BUF];
      char prefix_to[PATH_MAX_BUF];
      snprintf(prefix_from, sizeof(prefix_from), "%s%c", flat_from,
               FLAT_SEPARATOR);
      snprintf(prefix_to, sizeof(prefix_to), "%s%c", flat_to, FLAT_SEPARATOR);
      size_t p_len = strlen(prefix_from);

      while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.')
          continue;
        if (strncmp(entry->d_name, prefix_from, p_len) == 0) {
          char old_child[PATH_MAX_LARGE];
          char new_child[PATH_MAX_LARGE];
          snprintf(old_child, sizeof(old_child), "%s/%s", g_local_path,
                   entry->d_name);
          snprintf(new_child, sizeof(new_child), "%s/%s%s", g_local_path,
                   prefix_to, entry->d_name + p_len);
          if (rename(old_child, new_child) < 0) {
            res = -errno;
            break;
          }
        }
      }
      closedir(dir);
    }
  } else {
    res = ensure_local(from, local_from);
    if (res < 0)
      return res;
    if (rename(local_from, local_to) < 0)
      return -errno;
  }

  if (res == 0) {
    if (is_exact_tombstoned(to))
      remove_tombstone(to);
    create_tombstone(from);
  }
  return res;
}

/* -------------------------------------------------------------------------- */
/*                           readdir Helper Functions                         */
/* -------------------------------------------------------------------------- */

static int seen_contains(char **seen, size_t n, const char *name) {
  for (size_t i = 0; i < n; i++)
    if (strcmp(seen[i], name) == 0)
      return 1;
  return 0;
}

static int seen_add(char ***seen, size_t *count, size_t *cap,
                    const char *name) {
  if (seen_contains(*seen, *count, name))
    return 1;
  if (*count >= *cap) {
    size_t nc = (*cap == 0) ? 32 : *cap * 2;
    char **ns = realloc(*seen, nc * sizeof(char *));
    if (!ns)
      return -1;
    *seen = ns;
    *cap = nc;
  }
  char *dup = strdup(name);
  if (!dup)
    return -1;
  (*seen)[(*count)++] = dup;
  return 0;
}

static int extract_base(const char *name, char *buf, size_t bufsize) {
  if (ends_with(name, ".deleted")) {
    size_t len = strlen(name) - 8;
    if (len >= bufsize)
      return -1;
    memcpy(buf, name, len);
    buf[len] = '\0';
    return 1;
  }
  if (ends_with(name, ".dir")) {
    size_t len = strlen(name) - 4;
    if (len >= bufsize)
      return -1;
    memcpy(buf, name, len);
    buf[len] = '\0';
    return 0;
  }
  if (strlen(name) >= bufsize)
    return -1;
  strcpy(buf, name);
  return 0;
}

static int cow_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                       off_t offset, struct fuse_file_info *fi,
                       enum fuse_readdir_flags flags) {
  (void)offset;
  (void)fi;
  (void)flags;

  filler(buf, ".", NULL, 0, 0);
  filler(buf, "..", NULL, 0, 0);

  char **seen = NULL;
  size_t seen_count = 0, seen_cap = 0;
  char name_buf[PATH_MAX];

  DIR *d_local = opendir(g_local_path);
  if (d_local) {
    struct dirent *entry;

    char p_clean_buf[PATH_MAX];
    const char *p_clean = (path[0] == '/') ? path + 1 : path;
    snprintf(p_clean_buf, sizeof(p_clean_buf), "%s", p_clean);
    size_t len = strlen(p_clean_buf);
    while (len > 0 && p_clean_buf[len - 1] == '/') {
      p_clean_buf[len - 1] = '\0';
      len--;
    }
    p_clean = p_clean_buf;

    if (strlen(p_clean) == 0) {
      while ((entry = readdir(d_local)) != NULL) {
        if (entry->d_name[0] == '.')
          continue;
        int type = extract_base(entry->d_name, name_buf, sizeof(name_buf));
        if (type < 0)
          continue;
        if (strchr(name_buf, FLAT_SEPARATOR))
          continue;

        if (type == 1) {
          seen_add(&seen, &seen_count, &seen_cap, name_buf);
        } else {
          /* FIX: Pass NULL to filler instead of doing expensive cow_getattr
           * calls */
          if (seen_add(&seen, &seen_count, &seen_cap, name_buf) == 0) {
            filler(buf, name_buf, NULL, 0, 0);
          }
        }
      }
    } else {
      char prefix[PATH_MAX_BUF];
      snprintf(prefix, sizeof(prefix), "%s%c", p_clean, FLAT_SEPARATOR);
      size_t p_len = strlen(prefix);

      while ((entry = readdir(d_local)) != NULL) {
        if (entry->d_name[0] == '.')
          continue;
        if (strncmp(entry->d_name, prefix, p_len) != 0)
          continue;
        const char *sub = entry->d_name + p_len;
        int type = extract_base(sub, name_buf, sizeof(name_buf));
        if (type < 0)
          continue;
        if (strchr(name_buf, FLAT_SEPARATOR))
          continue;

        if (type == 1) {
          seen_add(&seen, &seen_count, &seen_cap, name_buf);
        } else {
          if (seen_add(&seen, &seen_count, &seen_cap, name_buf) == 0) {
            filler(buf, name_buf, NULL, 0, 0);
          }
        }
      }
    }
    closedir(d_local);
  }

  char src_dir[PATH_MAX_COMBINED];
  get_source_path(path, src_dir);
  DIR *d_src = opendir(src_dir);
  if (d_src) {
    struct dirent *entry;
    while ((entry = readdir(d_src)) != NULL) {
      if (entry->d_name[0] == '.')
        continue;

      char item_path[PATH_MAX_COMBINED];
      if (strcmp(path, "/") == 0)
        snprintf(item_path, sizeof(item_path), "/%s", entry->d_name);
      else
        snprintf(item_path, sizeof(item_path), "%s/%s", path, entry->d_name);

      if (!is_tombstoned(item_path)) {
        if (seen_add(&seen, &seen_count, &seen_cap, entry->d_name) == 0) {
          filler(buf, entry->d_name, NULL, 0, 0);
        }
      }
    }
    closedir(d_src);
  }

  for (size_t i = 0; i < seen_count; i++)
    free(seen[i]);
  free(seen);
  return 0;
}

/* -------------------------------------------------------------------------- */
/*                                Initialization                              */
/* -------------------------------------------------------------------------- */

static struct fuse_operations cow_oper = {
    .getattr = cow_getattr,
    .open = cow_open,
    .read = cow_read,
    .write = cow_write,
    .release = cow_release,
    .opendir = cow_opendir,
    .readdir = cow_readdir,
    .releasedir = cow_releasedir,
    .mkdir = cow_mkdir,
    .create = cow_create,
    .chmod = cow_chmod,
    .chown = cow_chown,
    .utimens = cow_utimens,
    .truncate = cow_truncate,
    .unlink = cow_unlink,
    .rmdir = cow_rmdir,
    .rename = cow_rename,
    .symlink = cow_symlink,
    .readlink = cow_readlink,
    .link = cow_link,
    .flush = cow_flush,
    .fsync = cow_fsync,
};

/* FIX: Preload tombstone count to allow fast is_tombstoned bypassing */
static void init_tombstone_count() {
  DIR *dir = opendir(g_local_path);
  if (!dir)
    return;
  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (ends_with(entry->d_name, ".deleted")) {
      g_tombstone_count++;
    }
  }
  closedir(dir);
}

int main(int argc, char *argv[]) {
  if (argc < 4) {
    fprintf(stderr,
            "Usage: %s <source_dir> <local_overlay_dir> <mountpoint> "
            "[FUSE_OPTIONS]\n",
            argv[0]);
    return EXIT_FAILURE;
  }

  if (realpath(argv[1], g_source_path) == NULL) {
    perror("Failed to resolve source path");
    return EXIT_FAILURE;
  }
  if (realpath(argv[2], g_local_path) == NULL) {
    perror("Failed to resolve local path");
    return EXIT_FAILURE;
  }

  init_tombstone_count();

  int fuse_argc = argc - 2;
  char **fuse_argv = malloc((fuse_argc + 1) * sizeof(char *));
  if (!fuse_argv) {
    perror("Failed to allocate memory");
    return EXIT_FAILURE;
  }

  fuse_argv[0] = argv[0];
  fuse_argv[1] = argv[3];
  for (int i = 4; i < argc; i++)
    fuse_argv[i - 2] = argv[i];
  fuse_argv[fuse_argc] = NULL;

  printf("Starting Safe CoW Filesystem...\n");
  printf("Source (RO): %s\n", g_source_path);
  printf("Overlay (RW): %s\n", g_local_path);
  printf("Mounting at: %s\n", fuse_argv[1]);

  return fuse_main(fuse_argc, fuse_argv, &cow_oper, NULL);
}
