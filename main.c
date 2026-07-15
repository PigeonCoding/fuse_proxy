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

// A larger buffer limit specifically for combined paths (e.g., directory +
// filename)
#define PATH_MAX_COMBINED (PATH_MAX * 2)

// Global configuration paths
static char g_source_path[PATH_MAX];
static char g_local_path[PATH_MAX];

/* -------------------------------------------------------------------------- */
/*                               Helper Functions                            */
/* -------------------------------------------------------------------------- */

// Converts a FUSE path (e.g. "/foo/bar") to its flat representation
// inside the local directory. out_path must be of size PATH_MAX_COMBINED.
static void get_flat_local_path(const char *fuse_path, char *out_path) {
  char flat_name[PATH_MAX];
  size_t i = 0;

  const char *p = (fuse_path[0] == '/') ? fuse_path + 1 : fuse_path;

  if (*p == '\0') {
    snprintf(out_path, PATH_MAX_COMBINED, "%s", g_local_path);
    return;
  }

  while (*p && i < PATH_MAX - 1) {
    if (*p == '/') {
      flat_name[i++] = '_';
    } else {
      flat_name[i++] = *p;
    }
    p++;
  }
  flat_name[i] = '\0';

  snprintf(out_path, PATH_MAX_COMBINED, "%s/%s", g_local_path, flat_name);
}

// Builds the absolute path to the read-only source directory.
// out_path must be of size PATH_MAX_COMBINED.
static void get_source_path(const char *fuse_path, char *out_path) {
  snprintf(out_path, PATH_MAX_COMBINED, "%s%s", g_source_path, fuse_path);
}

// Checks if a path is marked as deleted (tombstoned) in local storage
static int is_tombstoned(const char *fuse_path) {
  char tomb_path[PATH_MAX_COMBINED + 16];
  get_flat_local_path(fuse_path, tomb_path);
  strncat(tomb_path, ".deleted", 15);
  return (access(tomb_path, F_OK) == 0);
}

// Creates a tombstone marker for a deleted file
static int create_tombstone(const char *fuse_path) {
  char tomb_path[PATH_MAX_COMBINED + 16];
  get_flat_local_path(fuse_path, tomb_path);
  strncat(tomb_path, ".deleted", 15);

  int fd = open(tomb_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
  if (fd < 0)
    return -errno;
  close(fd);
  return 0;
}

// Removes a tombstone marker if it exists
static void remove_tombstone(const char *fuse_path) {
  char tomb_path[PATH_MAX_COMBINED + 16];
  get_flat_local_path(fuse_path, tomb_path);
  strncat(tomb_path, ".deleted", 15);
  unlink(tomb_path);
}

// Physically copies a file from source to the local overlay (CoW)
static int copy_file(const char *src_path, const char *dest_path, mode_t mode) {
  int src_fd = open(src_path, O_RDONLY);
  if (src_fd < 0)
    return -errno;

  int dest_fd = open(dest_path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (dest_fd < 0) {
    int err = -errno;
    close(src_fd);
    return err;
  }

  char buf[8192];
  ssize_t n_read;
  while ((n_read = read(src_fd, buf, sizeof(buf))) > 0) {
    ssize_t n_written = write(dest_fd, buf, n_read);
    if (n_written != n_read) {
      int err = (n_written < 0) ? -errno : -ENOSPC;
      close(src_fd);
      close(dest_fd);
      unlink(dest_path);
      return err;
    }
  }

  close(src_fd);
  close(dest_fd);
  return 0;
}

// Ensures a file exists locally in the writable overlay.
static int ensure_local(const char *fuse_path, char *out_local_path) {
  get_flat_local_path(fuse_path, out_local_path);

  if (access(out_local_path, F_OK) == 0) {
    return 0;
  }

  if (is_tombstoned(fuse_path)) {
    return -ENOENT;
  }

  char src_path[PATH_MAX_COMBINED];
  get_source_path(fuse_path, src_path);

  struct stat st;
  if (stat(src_path, &st) < 0) {
    return -errno;
  }

  if (S_ISREG(st.st_mode)) {
    int res = copy_file(src_path, out_local_path, st.st_mode);
    if (res < 0)
      return res;
  } else if (S_ISDIR(st.st_mode)) {
    char dir_marker[PATH_MAX_COMBINED + 16];
    snprintf(dir_marker, sizeof(dir_marker), "%s.dir", out_local_path);
    int fd = open(dir_marker, O_CREAT | O_WRONLY | O_TRUNC, st.st_mode);
    if (fd < 0)
      return -errno;
    close(fd);
  }

  return 0;
}

// Resolves the path to use for read-only operations
static int get_real_path(const char *fuse_path, char *out_path) {
  if (is_tombstoned(fuse_path)) {
    return -ENOENT;
  }

  get_flat_local_path(fuse_path, out_path);
  if (access(out_path, F_OK) == 0) {
    return 0;
  }

  get_source_path(fuse_path, out_path);
  if (access(out_path, F_OK) == 0) {
    return 0;
  }

  return -ENOENT;
}

/* -------------------------------------------------------------------------- */
/*                               FUSE Callbacks                               */
/* -------------------------------------------------------------------------- */

static int cow_getattr(const char *path, struct stat *stbuf,
                       struct fuse_file_info *fi) {
  (void)fi;
  char real_path[PATH_MAX_COMBINED];
  int res = get_real_path(path, real_path);
  if (res < 0)
    return res;

  // Use lstat instead of stat so symlink metadata isn't followed
  if (lstat(real_path, stbuf) < 0) {
    return -errno;
  }
  return 0;
}
static int cow_open(const char *path, struct fuse_file_info *fi) {
  char local_path[PATH_MAX_COMBINED];

  if ((fi->flags & O_ACCMODE) != O_RDONLY) {
    int res = ensure_local(path, local_path);
    if (res < 0)
      return res;

    int fd = open(local_path, fi->flags);
    if (fd < 0)
      return -errno;
    fi->fh = fd;
    return 0;
  }

  char real_path[PATH_MAX_COMBINED];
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
  char local_from[PATH_MAX_COMBINED];
  get_flat_local_path(from, local_from);

  if (is_tombstoned(from)) {
    remove_tombstone(from);
  }

  if (symlink(to, local_from) < 0)
    return -errno;
  return 0;
}

static int cow_readlink(const char *path, char *buf, size_t size) {
  char real_path[PATH_MAX_COMBINED];
  int res = get_real_path(path, real_path);
  if (res < 0)
    return res;

  ssize_t len = readlink(real_path, buf, size - 1);
  if (len < 0)
    return -errno;

  buf[len] = '\0'; // Ensure null-termination
  return 0;
}

static int cow_link(const char *from, const char *to) {
  char local_from[PATH_MAX_COMBINED];
  char local_to[PATH_MAX_COMBINED];

  // Ensure the source file is copied to the local overlay before linking it
  int res = ensure_local(from, local_from);
  if (res < 0)
    return res;

  get_flat_local_path(to, local_to);
  if (is_tombstoned(to)) {
    remove_tombstone(to);
  }

  if (link(local_from, local_to) < 0)
    return -errno;
  return 0;
}

static int cow_read(const char *path, char *buf, size_t size, off_t offset,
                    struct fuse_file_info *fi) {
  (void)path;
  int fd = fi->fh;
  ssize_t res = pread(fd, buf, size, offset);
  if (res < 0)
    return -errno;
  return res;
}

static int cow_write(const char *path, const char *buf, size_t size,
                     off_t offset, struct fuse_file_info *fi) {
  (void)path;
  int fd = fi->fh;
  ssize_t res = pwrite(fd, buf, size, offset);
  if (res < 0)
    return -errno;
  return res;
}

static int cow_release(const char *path, struct fuse_file_info *fi) {
  (void)path;
  close(fi->fh);
  return 0;
}

static int cow_mkdir(const char *path, mode_t mode) {
  (void)mode;
  char local_path[PATH_MAX_COMBINED];
  char marker_path[PATH_MAX_COMBINED + 16];

  // 1. Get the flat path mapping for the directory
  get_flat_local_path(path, local_path);

  // 2. Create the .dir marker filename
  snprintf(marker_path, sizeof(marker_path), "%s.dir", local_path);

  // 3. Clear any old tombstone if it was previously deleted
  if (is_tombstoned(path)) {
    remove_tombstone(path);
  }

  // 4. Create an empty file as the directory marker
  int fd = open(marker_path, O_CREAT | O_WRONLY | O_TRUNC, 0666);
  if (fd < 0)
    return -errno;
  close(fd);

  return 0;
}
static int cow_create(const char *path, mode_t mode,
                      struct fuse_file_info *fi) {
  if (is_tombstoned(path)) {
    remove_tombstone(path);
  }

  char local_path[PATH_MAX_COMBINED];
  get_flat_local_path(path, local_path);

  int fd = open(local_path, fi->flags | O_CREAT, mode);
  if (fd < 0)
    return -errno;
  fi->fh = fd;
  return 0;
}

static int cow_chmod(const char *path, mode_t mode, struct fuse_file_info *fi) {
  (void)fi;
  char local_path[PATH_MAX_COMBINED];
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
  char local_path[PATH_MAX_COMBINED];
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
  char local_path[PATH_MAX_COMBINED];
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
  char local_path[PATH_MAX_COMBINED];
  int res = ensure_local(path, local_path);
  if (res < 0)
    return res;

  if (truncate(local_path, size) < 0)
    return -errno;
  return 0;
}

static int cow_unlink(const char *path) {
  char local_path[PATH_MAX_COMBINED];
  get_flat_local_path(path, local_path);

  unlink(local_path);
  return create_tombstone(path);
}

static int cow_rmdir(const char *path) {
  char local_path[PATH_MAX_COMBINED];
  get_flat_local_path(path, local_path);

  char dir_marker[PATH_MAX_COMBINED + 16];
  snprintf(dir_marker, sizeof(dir_marker), "%s.dir", local_path);
  unlink(dir_marker);

  return create_tombstone(path);
}

static int cow_rename(const char *from, const char *to, unsigned int flags) {
  if (flags)
    return -EINVAL;

  char local_from[PATH_MAX_COMBINED];
  char local_to[PATH_MAX_COMBINED];
  get_flat_local_path(from, local_from);
  get_flat_local_path(to, local_to);

  char marker_from[PATH_MAX_COMBINED + 16];
  char marker_to[PATH_MAX_COMBINED + 16];
  snprintf(marker_from, sizeof(marker_from), "%s.dir", local_from);
  snprintf(marker_to, sizeof(marker_to), "%s.dir", local_to);

  int is_dir = (access(marker_from, F_OK) == 0);

  if (is_dir) {
    if (rename(marker_from, marker_to) < 0)
      return -errno;
  } else {
    if (rename(local_from, local_to) < 0)
      return -errno;
  }

  if (is_dir) {
    DIR *dir = opendir(g_local_path);
    if (dir) {
      struct dirent *entry;
      char prefix_from[PATH_MAX_COMBINED];
      char prefix_to[PATH_MAX_COMBINED];

      const char *f_clean = (from[0] == '/') ? from + 1 : from;
      const char *t_clean = (to[0] == '/') ? to + 1 : to;
      snprintf(prefix_from, sizeof(prefix_from), "_%s_", f_clean);
      snprintf(prefix_to, sizeof(prefix_to), "_%s_", t_clean);

      size_t p_len = strlen(prefix_from);

// Define a large buffer to satisfy the compiler's theoretical path limits
#define PATH_MAX_LARGE (PATH_MAX * 4)

      while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, prefix_from, p_len) == 0) {
          char old_child_path[PATH_MAX_LARGE];
          char new_child_path[PATH_MAX_LARGE];

          snprintf(old_child_path, sizeof(old_child_path), "%s/%s",
                   g_local_path, entry->d_name);
          snprintf(new_child_path, sizeof(new_child_path), "%s/%s%s",
                   g_local_path, prefix_to, entry->d_name + p_len);

          rename(old_child_path, new_child_path);
        }
      }
#undef PATH_MAX_LARGE
      closedir(dir);
    }
  }

  remove_tombstone(to);
  create_tombstone(from);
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
  size_t seen_count = 0;
  size_t seen_capacity = 0;

#define ADD_SEEN(name)                                                         \
  do {                                                                         \
    int found = 0;                                                             \
    for (size_t i = 0; i < seen_count; i++) {                                  \
      if (strcmp(seen[i], (name)) == 0) {                                      \
        found = 1;                                                             \
        break;                                                                 \
      }                                                                        \
    }                                                                          \
    if (!found) {                                                              \
      if (seen_count >= seen_capacity) {                                       \
        seen_capacity = seen_capacity == 0 ? 32 : seen_capacity * 2;           \
        seen = realloc(seen, seen_capacity * sizeof(char *));                  \
      }                                                                        \
      seen[seen_count++] = strdup(name);                                       \
      filler(buf, (name), NULL, 0, 0);                                         \
    }                                                                          \
  } while (0)

  // 1. Scan the local overlay directory
  DIR *d_local = opendir(g_local_path);
  if (d_local) {
    struct dirent *entry;
    char prefix[PATH_MAX_COMBINED];
    const char *p_clean = (path[0] == '/') ? path + 1 : path;

    if (strlen(p_clean) == 0) {
      while ((entry = readdir(d_local)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
          continue;

        // If it's a tombstone or a directory marker, ignore it here
        // but keep track of it so we don't list the underlying source file
        if (strstr(entry->d_name, ".deleted") != NULL ||
            strstr(entry->d_name, ".dir") != NULL) {
          char name_buf[PATH_MAX];
          strncpy(name_buf, entry->d_name, sizeof(name_buf));
          char *dot = strchr(name_buf, '.');
          if (dot)
            *dot = '\0';

          // Add it to our "seen" track list so the source runner skips it,
          // but DO NOT call filler() to expose it to the user yet
          if (strlen(name_buf) > 0) {
            int found = 0;
            for (size_t i = 0; i < seen_count; i++) {
              if (strcmp(seen[i], name_buf) == 0) {
                found = 1;
                break;
              }
            }
            if (!found) {
              if (seen_count >= seen_capacity) {
                seen_capacity = seen_capacity == 0 ? 32 : seen_capacity * 2;
                seen = realloc(seen, seen_capacity * sizeof(char *));
              }
              seen[seen_count++] = strdup(name_buf);
            }
          }
          continue;
        }

        if (strstr(entry->d_name, "_") == NULL) {
          ADD_SEEN(entry->d_name);
        }
      }
    } else {
      snprintf(prefix, sizeof(prefix), "_%s_", p_clean);
      size_t p_len = strlen(prefix);
      while ((entry = readdir(d_local)) != NULL) {
        if (strncmp(entry->d_name, prefix, p_len) == 0) {
          const char *sub_name = entry->d_name + p_len;

          if (strstr(sub_name, ".deleted") != NULL ||
              strstr(sub_name, ".dir") != NULL) {
            char name_buf[PATH_MAX];
            strncpy(name_buf, sub_name, sizeof(name_buf));
            char *dot = strchr(name_buf, '.');
            if (dot)
              *dot = '\0';

            if (strlen(name_buf) > 0) {
              int found = 0;
              for (size_t i = 0; i < seen_count; i++) {
                if (strcmp(seen[i], name_buf) == 0) {
                  found = 1;
                  break;
                }
              }
              if (!found) {
                if (seen_count >= seen_capacity) {
                  seen_capacity = seen_capacity == 0 ? 32 : seen_capacity * 2;
                  seen = realloc(seen, seen_capacity * sizeof(char *));
                }
                seen[seen_count++] = strdup(name_buf);
              }
            }
            continue;
          }

          if (strchr(sub_name, '_') == NULL) {
            ADD_SEEN(sub_name);
          }
        }
      }
    }
    closedir(d_local);
  }

  // 2. Scan the read-only source directory
  char src_dir_path[PATH_MAX_COMBINED];
  get_source_path(path, src_dir_path);
  DIR *d_src = opendir(src_dir_path);
  if (d_src) {
    struct dirent *entry;
    while ((entry = readdir(d_src)) != NULL) {
      if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
        continue;

      // Clean up path concatenation to prevent double slashes (e.g.
      // "//file.txt")
      char item_path[PATH_MAX_COMBINED];
      if (strcmp(path, "/") == 0) {
        snprintf(item_path, sizeof(item_path), "/%s", entry->d_name);
      } else {
        snprintf(item_path, sizeof(item_path), "%s/%s", path, entry->d_name);
      }

      // Fallback safety check: verify against our tracker AND the tombstone
      // check
      if (!is_tombstoned(item_path)) {
        ADD_SEEN(entry->d_name);
      }
    }
    closedir(d_src);
  }

  for (size_t i = 0; i < seen_count; i++) {
    free(seen[i]);
  }
  free(seen);
  return 0;
}
/* -------------------------------------------------------------------------- */
/*                                Initialization                              */
/* -------------------------------------------------------------------------- */

static struct fuse_operations pass_oper = {
    .getattr = cow_getattr,
    .open = cow_open,
    .read = cow_read,
    .write = cow_write,
    .release = cow_release,
    .mkdir = cow_mkdir,
    .create = cow_create,
    .chmod = cow_chmod,
    .chown = cow_chown,
    .utimens = cow_utimens,
    .truncate = cow_truncate,
    .unlink = cow_unlink,
    .rmdir = cow_rmdir,
    .rename = cow_rename,
    .readdir = cow_readdir,
    .symlink = cow_symlink,
    .readlink = cow_readlink,
    .link = cow_link,
};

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

  int fuse_argc = argc - 2;
  char **fuse_argv = malloc((fuse_argc + 1) * sizeof(char *));
  if (!fuse_argv) {
    perror("Failed to allocate memory");
    return EXIT_FAILURE;
  }

  fuse_argv[0] = argv[0];
  fuse_argv[1] = argv[3];
  for (int i = 4; i < argc; i++) {
    fuse_argv[i - 2] = argv[i];
  }
  fuse_argv[fuse_argc] = NULL;

  printf("Starting Safe CoW Filesystem...\n");
  printf("Source (RO): %s\n", g_source_path);
  printf("Overlay (RW): %s\n", g_local_path);
  printf("Mounting at: %s\n", fuse_argv[1]);

  return fuse_main(fuse_argc, fuse_argv, &pass_oper, NULL);
}
