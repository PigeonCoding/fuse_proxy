#define FUSE_USE_VERSION 31

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sqlite3.h>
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

static sqlite3 *g_db;

/* FUSE serves requests from multiple worker threads. The cached prepared
 * statements and the g_db connection are NOT thread-safe by default, so all
 * SQLite access must be serialized. */
static pthread_mutex_t g_db_lock = PTHREAD_MUTEX_INITIALIZER;

/* FIX: Global counter to avoid expensive tombstone checks when none exist */
static int g_tombstone_count = 0;

/* -------------------------------------------------------------------------- */
/*                             SQLite State Store                            */
/* -------------------------------------------------------------------------- */

/* Cached prepared statements for the hot paths (avoids prepare + parse on
 * every FUSE operation, which is a large fraction of the per-op cost). */
static sqlite3_stmt *g_st_tomb_ins, *g_st_tomb_sel, *g_st_tomb_del;
static sqlite3_stmt *g_st_dir_sel, *g_st_dir_ups, *g_st_dir_del;

static sqlite3_stmt *stmt_prepare(const char *sql) {
  sqlite3_stmt *s = NULL;
  if (sqlite3_prepare_v2(g_db, sql, -1, &s, NULL) != SQLITE_OK)
    return NULL;
  return s;
}

static int db_init(const char *dbfile) {
  if (sqlite3_open(dbfile, &g_db) != SQLITE_OK) {
    fprintf(stderr, "sqlite: %s\n", sqlite3_errmsg(g_db));
    return -1;
  }
  char *err = NULL;
  const char *schema =
      "CREATE TABLE IF NOT EXISTS tombstones(path TEXT PRIMARY KEY);"
      "CREATE TABLE IF NOT EXISTS dirs("
      "  path TEXT PRIMARY KEY,"
      "  mode INTEGER NOT NULL DEFAULT 0"
      ");";
  if (sqlite3_exec(g_db, schema, NULL, NULL, &err) != SQLITE_OK) {
    fprintf(stderr, "sqlite schema: %s\n", err);
    sqlite3_free(err);
    return -1;
  }

  /* Bulk write speed: WAL avoids the delete-journal file per transaction and
   * synchronous=OFF skips the fsync on every commit. For an ephemeral CoW
   * overlay this is the dominant cost (e.g. `rm -r` on a large directory). */
  sqlite3_exec(g_db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=OFF;",
               NULL, NULL, NULL);

  g_st_tomb_ins = stmt_prepare("INSERT INTO tombstones(path) VALUES(?1) "
                               "ON CONFLICT(path) DO NOTHING");
  g_st_tomb_sel = stmt_prepare("SELECT 1 FROM tombstones WHERE path=?1");
  g_st_tomb_del = stmt_prepare("DELETE FROM tombstones WHERE path=?1");
  g_st_dir_sel =
      stmt_prepare("SELECT mode FROM dirs WHERE path=?1");
  g_st_dir_ups = stmt_prepare("INSERT INTO dirs(path, mode) VALUES(?1, ?2) "
                              "ON CONFLICT(path) DO UPDATE "
                              "SET mode=excluded.mode");
  g_st_dir_del = stmt_prepare("DELETE FROM dirs WHERE path=?1");

  return 0;
}

static void db_close(void) {
  if (g_db) {
    sqlite3_finalize(g_st_tomb_ins);
    sqlite3_finalize(g_st_tomb_sel);
    sqlite3_finalize(g_st_tomb_del);
    sqlite3_finalize(g_st_dir_sel);
    sqlite3_finalize(g_st_dir_ups);
    sqlite3_finalize(g_st_dir_del);
    sqlite3_close(g_db);
    g_db = NULL;
  }
}

/* Normalise a fuse path to its canonical form used as a DB key:
 * leading '/', no trailing '/' (except root is just "/"). */
static void canon_path(const char *path, char *out, size_t out_size) {
  if (path[0] == '\0') {
    snprintf(out, out_size, "/");
    return;
  }
  size_t len = strlen(path);
  while (len > 1 && path[len - 1] == '/')
    len--;
  if (len >= out_size)
    len = out_size - 1;
  memcpy(out, path, len);
  out[len] = '\0';
}

static int db_is_tombstoned(const char *path) {
  int row;
  pthread_mutex_lock(&g_db_lock);
  sqlite3_bind_text(g_st_tomb_sel, 1, path, -1, SQLITE_STATIC);
  int rc = sqlite3_step(g_st_tomb_sel);
  sqlite3_reset(g_st_tomb_sel);
  row = (rc == SQLITE_ROW);
  pthread_mutex_unlock(&g_db_lock);
  return row;
}

static int db_create_tombstone(const char *path) {
  int r = -1;
  pthread_mutex_lock(&g_db_lock);
  sqlite3_bind_text(g_st_tomb_ins, 1, path, -1, SQLITE_STATIC);
  int rc = sqlite3_step(g_st_tomb_ins);
  sqlite3_reset(g_st_tomb_ins);
  if (rc == SQLITE_DONE) {
    g_tombstone_count++;
    r = 0;
  }
  pthread_mutex_unlock(&g_db_lock);
  return r;
}

static void db_remove_tombstone(const char *path) {
  pthread_mutex_lock(&g_db_lock);
  sqlite3_bind_text(g_st_tomb_del, 1, path, -1, SQLITE_STATIC);
  sqlite3_step(g_st_tomb_del);
  if (sqlite3_changes(g_db) > 0 && g_tombstone_count > 0)
    g_tombstone_count--;
  sqlite3_reset(g_st_tomb_del);
  pthread_mutex_unlock(&g_db_lock);
}

static int db_dir_get(const char *path, mode_t *mode_out) {
  int exists;
  pthread_mutex_lock(&g_db_lock);
  sqlite3_bind_text(g_st_dir_sel, 1, path, -1, SQLITE_STATIC);
  exists = (sqlite3_step(g_st_dir_sel) == SQLITE_ROW);
  if (exists && mode_out)
    *mode_out = sqlite3_column_int(g_st_dir_sel, 0);
  sqlite3_reset(g_st_dir_sel);
  pthread_mutex_unlock(&g_db_lock);
  return exists;
}

static int db_is_dir(const char *path) { return db_dir_get(path, NULL); }

static int db_set_dir(const char *path, mode_t mode) {
  int r;
  pthread_mutex_lock(&g_db_lock);
  sqlite3_bind_text(g_st_dir_ups, 1, path, -1, SQLITE_STATIC);
  sqlite3_bind_int(g_st_dir_ups, 2, mode & 0777);
  int rc = sqlite3_step(g_st_dir_ups);
  sqlite3_reset(g_st_dir_ups);
  r = (rc == SQLITE_DONE) ? 0 : -1;
  pthread_mutex_unlock(&g_db_lock);
  return r;
}

static void db_remove_dir(const char *path) {
  pthread_mutex_lock(&g_db_lock);
  sqlite3_bind_text(g_st_dir_del, 1, path, -1, SQLITE_STATIC);
  sqlite3_step(g_st_dir_del);
  sqlite3_reset(g_st_dir_del);
  pthread_mutex_unlock(&g_db_lock);
}

/* Visit every direct child (single path component) of `canon` stored in the
 * given table. Returns 1 if cb requested to stop, else 0. */
static int db_visit_children(const char *table, const char *canon,
                             int (*cb)(const char *child, void *u),
                             void *u) {
  int stop = 0;
  pthread_mutex_lock(&g_db_lock);
  char sql[128];
  snprintf(sql, sizeof(sql), "SELECT path FROM %s WHERE path LIKE ?1", table);
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) == SQLITE_OK) {
    char pattern[PATH_MAX_BUF];
    if (strcmp(canon, "/") == 0)
      snprintf(pattern, sizeof(pattern), "/%%");
    else
      snprintf(pattern, sizeof(pattern), "%s/%%", canon);
    sqlite3_bind_text(stmt, 1, pattern, -1, SQLITE_STATIC);

    size_t off = (strcmp(canon, "/") == 0) ? 1 : strlen(canon) + 1;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      const char *p = (const char *)sqlite3_column_text(stmt, 0);
      if (!p)
        continue;
      const char *child = p + off;
      if (*child == '\0' || strchr(child, '/'))
        continue;
      if (cb(child, u)) {
        stop = 1;
        break;
      }
    }
    sqlite3_finalize(stmt);
  }
  pthread_mutex_unlock(&g_db_lock);
  return stop;
}

static void db_rename_prefix(const char *table, const char *from,
                             const char *to) {
  pthread_mutex_lock(&g_db_lock);
  char sql[128];
  snprintf(sql, sizeof(sql), "SELECT path FROM %s", table);
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
    pthread_mutex_unlock(&g_db_lock);
    return;
  }

  size_t flen = strlen(from);
  char **paths = NULL;
  size_t n = 0, cap = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *p = (const char *)sqlite3_column_text(stmt, 0);
    if (!p)
      continue;
    if (!(strcmp(p, from) == 0 ||
          (strncmp(p, from, flen) == 0 && p[flen] == '/')))
      continue;
    if (n >= cap) {
      size_t nc = cap == 0 ? 32 : cap * 2;
      char **ns = realloc(paths, nc * sizeof(char *));
      if (!ns)
        break;
      paths = ns;
      cap = nc;
    }
    paths[n++] = strdup(p);
  }
  sqlite3_finalize(stmt);

  char upd[128];
  snprintf(upd, sizeof(upd), "UPDATE %s SET path=?1 WHERE path=?2", table);
  for (size_t i = 0; i < n; i++) {
    sqlite3_stmt *us;
    if (sqlite3_prepare_v2(g_db, upd, -1, &us, NULL) != SQLITE_OK) {
      free(paths[i]);
      continue;
    }
    char new_path[PATH_MAX_COMBINED];
    snprintf(new_path, sizeof(new_path), "%s%s", to, paths[i] + flen);
    sqlite3_bind_text(us, 1, new_path, -1, SQLITE_STATIC);
    sqlite3_bind_text(us, 2, paths[i], -1, SQLITE_STATIC);
    sqlite3_step(us);
    sqlite3_finalize(us);
    free(paths[i]);
  }
  free(paths);
  pthread_mutex_unlock(&g_db_lock);
}

/* -------------------------------------------------------------------------- */
/*                               Helper Functions                            */
/* -------------------------------------------------------------------------- */

static int path_exists(const char *path) {
  struct stat st;
  return lstat(path, &st) == 0;
}

/* Unused: kept for reference of the original flat-name encoding. */
static void get_flat_local_path(const char *fuse_path, char *out_path) {
  char flat_name[PATH_MAX];
  size_t i = 0;
  const char *p = (fuse_path[0] == '/') ? fuse_path + 1 : fuse_path;

  size_t len = strlen(p);
  while (len > 0 && p[len - 1] == '/')
    len--;

  if (len == 0) {
    snprintf(out_path, PATH_MAX_BUF, "%s", g_local_path);
    return;
  }

  while (len > 0 && i < PATH_MAX - 1) {
    if (*p == '/') {
      flat_name[i++] = FLAT_SEPARATOR;
      while (len > 1 && *(p + 1) == '/')
        p++, len--;
    } else {
      flat_name[i++] = *p;
    }
    p++;
    len--;
  }
  flat_name[i] = '\0';

  snprintf(out_path, PATH_MAX_BUF, "%s/%s", g_local_path, flat_name);
}

static void get_source_path(const char *fuse_path, char *out_path) {
  snprintf(out_path, PATH_MAX_COMBINED, "%s%s", g_source_path, fuse_path);
}

static int is_exact_tombstoned(const char *fuse_path) {
  char canon[PATH_MAX];
  canon_path(fuse_path, canon, sizeof(canon));
  return db_is_tombstoned(canon);
}

static int is_tombstoned(const char *fuse_path) {
  if (g_tombstone_count == 0)
    return 0;
  if (is_exact_tombstoned(fuse_path))
    return 1;

  char buf[PATH_MAX];
  snprintf(buf, sizeof(buf), "%s", fuse_path);
  while (buf[0] && strcmp(buf, "/") != 0) {
    char *slash = strrchr(buf, '/');
    if (!slash)
      break;
    if (slash == buf) {
      buf[1] = '\0';
    } else {
      *slash = '\0';
    }
    if (is_exact_tombstoned(buf))
      return 1;
  }
  return 0;
}

static int create_tombstone(const char *fuse_path) {
  char canon[PATH_MAX];
  canon_path(fuse_path, canon, sizeof(canon));
  return db_create_tombstone(canon);
}

static void remove_tombstone(const char *fuse_path) {
  char canon[PATH_MAX];
  canon_path(fuse_path, canon, sizeof(canon));
  db_remove_tombstone(canon);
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
  char canon[PATH_MAX];
  canon_path(fuse_path, canon, sizeof(canon));
  if (db_is_dir(canon))
    return 1;

  char src_path[PATH_MAX_COMBINED];
  get_source_path(fuse_path, src_path);
  struct stat st;
  if (lstat(src_path, &st) == 0 && S_ISDIR(st.st_mode))
    return 1;

  return 0;
}

static int ensure_local(const char *fuse_path, char *out_local_path) {
  get_flat_local_path(fuse_path, out_local_path);

  if (path_exists(out_local_path))
    return 0;

  if (is_tombstoned(fuse_path))
    return -ENOENT;

  char canon[PATH_MAX];
  canon_path(fuse_path, canon, sizeof(canon));
  if (db_is_dir(canon)) {
    /* A virtual directory has no backing file. */
    return -EISDIR;
  }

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
    return -EISDIR;
  }

  return 0;
}

static int get_real_path(const char *fuse_path, char *out_path) {
  if (is_tombstoned(fuse_path))
    return -ENOENT;

  get_flat_local_path(fuse_path, out_path);
  if (path_exists(out_path))
    return 0;

  char canon[PATH_MAX];
  canon_path(fuse_path, canon, sizeof(canon));
  if (db_is_dir(canon)) {
    char src_path[PATH_MAX_COMBINED];
    get_source_path(fuse_path, src_path);
    if (path_exists(src_path)) {
      snprintf(out_path, PATH_MAX_BUF, "%s", src_path);
      return 0;
    }
    return -ENOENT;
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

  char canon[PATH_MAX];
  canon_path(path, canon, sizeof(canon));
  mode_t dirmode = 0;
  if (db_dir_get(canon, &dirmode)) {
    memset(stbuf, 0, sizeof(*stbuf));
    stbuf->st_mode = S_IFDIR | (dirmode & 0777);
    stbuf->st_nlink = 2;
    stbuf->st_size = 0;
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
    if (is_directory(path) && !path_exists(real_path))
      return -EISDIR;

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
  /* flush is invoked on every close(), even for read-only descriptors.
   * Calling fsync() here forces a full disk sync per file close, which makes
   * write-heavy workloads (e.g. `bun install`) extremely slow on a spinning
   * HDD. There is no requirement to fsync here: explicit durability is handled
   * by cow_fsync (FUSE_FSYNC), which the kernel sends on real fsync() calls. */
  (void)path;
  (void)fi;
  return 0;
}

static int cow_fsync(const char *path, int isdatasync,
                     struct fuse_file_info *fi) {
  (void)path;
  (void)isdatasync;
  if (fi && fi->fh) {
    if (fsync(fi->fh) < 0)
      return -errno;
  }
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

  char canon[PATH_MAX];
  canon_path(path, canon, sizeof(canon));
  return db_set_dir(canon, mode);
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
  char canon[PATH_MAX];
  canon_path(path, canon, sizeof(canon));
  if (is_directory(path)) {
    if (db_is_dir(canon))
      return db_set_dir(canon, mode);
    return 0;
  }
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
  if (is_directory(path))
    return 0;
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
  if (is_directory(path))
    return 0;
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
  if (!is_directory(path))
    return -ENOTDIR;
  char canon[PATH_MAX];
  canon_path(path, canon, sizeof(canon));
  db_remove_dir(canon);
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
    char canon[PATH_MAX];
    canon_path(fuse_path, canon, sizeof(canon));
    db_set_dir(canon, st.st_mode & 0777);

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

  char canon_from[PATH_MAX], canon_to[PATH_MAX];
  canon_path(from, canon_from, sizeof(canon_from));
  canon_path(to, canon_to, sizeof(canon_to));

  {
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", to);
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

    db_rename_prefix("dirs", canon_from, canon_to);
    db_rename_prefix("tombstones", canon_from, canon_to);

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

struct rdx_ctx {
  void *buf;
  fuse_fill_dir_t filler;
  char **seen;
  size_t *count;
  size_t *cap;
};

static int rdx_emit(const char *child, void *u) {
  struct rdx_ctx *c = u;
  if (seen_add(&c->seen, c->count, c->cap, child) == 0) {
    if (c->filler(c->buf, child, NULL, 0, 0))
      return 1;
  }
  return 0;
}

static int rdx_suppress(const char *child, void *u) {
  struct rdx_ctx *c = u;
  seen_add(&c->seen, c->count, c->cap, child);
  return 0;
}

/* Emit local content files (CoW copies / symlinks) that are direct children
 * of the canonical directory `canon`. */
static int content_visit_children(const char *canon,
                                  int (*cb)(const char *child, void *u),
                                  void *u) {
  DIR *d = opendir(g_local_path);
  if (!d)
    return 0;
  struct dirent *entry;
  size_t pre = strlen(canon); /* "/" or "/foo" */
  int root = (pre == 1);

  while ((entry = readdir(d)) != NULL) {
    if (entry->d_name[0] == '.')
      continue;

    char dec[PATH_MAX];
    snprintf(dec, sizeof(dec), "%s", entry->d_name);
    for (char *q = dec; *q; q++)
      if (*q == FLAT_SEPARATOR)
        *q = '/';

    const char *child = NULL;
    if (root) {
      if (!strchr(dec, '/'))
        child = dec;
    } else if (strncmp(dec, canon + 1, pre - 1) == 0 && dec[pre - 1] == '/') {
      const char *rest = dec + pre;
      if (!strchr(rest, '/'))
        child = rest;
    }
    if (!child || *child == '\0')
      continue;
    if (cb(child, u)) {
      closedir(d);
      return 1;
    }
  }
  closedir(d);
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

  char canon[PATH_MAX];
  canon_path(path, canon, sizeof(canon));

  char **seen = NULL;
  size_t seen_count = 0, seen_cap = 0;
  struct rdx_ctx ctx = {buf, filler, seen, &seen_count, &seen_cap};

  db_visit_children("tombstones", canon, rdx_suppress, &ctx);
  db_visit_children("dirs", canon, rdx_emit, &ctx);
  content_visit_children(canon, rdx_emit, &ctx);

  char src_dir[PATH_MAX_COMBINED];
  get_source_path(path, src_dir);
  DIR *d_src = opendir(src_dir);
  if (d_src) {
    struct dirent *entry;
    while ((entry = readdir(d_src)) != NULL) {
      if (entry->d_name[0] == '.')
        continue;
      if (rdx_emit(entry->d_name, &ctx))
        break;
    }
    closedir(d_src);
  }

  seen = ctx.seen;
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

static void init_tombstone_count() {
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(g_db, "SELECT COUNT(*) FROM tombstones", -1, &stmt,
                         NULL) != SQLITE_OK)
    return;
  if (sqlite3_step(stmt) == SQLITE_ROW)
    g_tombstone_count = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);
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

  char db_path[PATH_MAX_BUF];
  snprintf(db_path, sizeof(db_path), "%s/.cow.db", g_local_path);
  if (db_init(db_path) < 0)
    return EXIT_FAILURE;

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
  printf("State DB: %s\n", db_path);
  printf("Mounting at: %s\n", fuse_argv[1]);

  int ret = fuse_main(fuse_argc, fuse_argv, &cow_oper, NULL);
  db_close();
  return ret;
}