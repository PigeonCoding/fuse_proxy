#define FUSE_USE_VERSION 31

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// Define the actual directory on your host machine to read from
char *source_dir = "/tmp/t";

// Helper function to resolve a FUSE path to the real host path
static void get_real_path(const char *fuse_path, char *real_path) {
  sprintf(real_path, "%s%s", source_dir, fuse_path);
}

// 1. Get File Attributes from the host
static int pass_getattr(const char *path, struct stat *stbuf,
                        struct fuse_file_info *fi) {
  (void)fi;
  char real_path[PATH_MAX];
  get_real_path(path, real_path);

  // Call standard lstat on the real file path
  if (lstat(real_path, stbuf) == -1) {
    return -errno; // Return the negative error code to FUSE
  }
  return 0;
}

// 2. Read Directory Contents from the host
static int pass_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                        off_t offset, struct fuse_file_info *fi,
                        enum fuse_readdir_flags flags) {
  (void)offset;
  (void)fi;
  (void)flags;

  char real_path[PATH_MAX];
  get_real_path(path, real_path);

  DIR *dp = opendir(real_path);
  if (dp == NULL) {
    return -errno;
  }

  struct dirent *de;
  while ((de = readdir(dp)) != NULL) {
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_ino = de->d_ino;
    st.st_mode = de->d_type << 12; // Convert dirent type to stat mode

    // Fill FUSE buffer with the file names found in the source directory
    if (filler(buf, de->d_name, &st, 0, 0)) {
      break;
    }
  }

  closedir(dp);
  return 0;
}

// 3. Open File on the host
static int pass_open(const char *path, struct fuse_file_info *fi) {
  char real_path[PATH_MAX];
  get_real_path(path, real_path);

  int fd = open(real_path, fi->flags);
  if (fd == -1) {
    return -errno;
  }

  // Store the real file descriptor inside the FUSE file info
  // so we don't have to reopen it during 'read'
  fi->fh = fd;
  return 0;
}

// 4. Read File Content from the host file descriptor
static int pass_read(const char *path, char *buf, size_t size, off_t offset,
                     struct fuse_file_info *fi) {
  (void)path;

  // Read directly from the file descriptor stored during 'open' using pread
  int res = pread(fi->fh, buf, size, offset);
  if (res == -1) {
    return -errno;
  }

  return res; // Returns bytes actually read
}

// 5. Release (Close) File
static int pass_release(const char *path, struct fuse_file_info *fi) {
  (void)path;
  close(fi->fh); // Close the real host file descriptor
  return 0;
}

static const struct fuse_operations pass_oper = {
    .getattr = pass_getattr,
    .readdir = pass_readdir,
    .open = pass_open,
    .read = pass_read,
    .release = pass_release,
};

int main(int argc, char *argv[]) {

  source_dir = argv[1];
  argc--;
  argv[1] = argv[0];
  argv++;
  printf("%s\n", source_dir);

  return fuse_main(argc, argv, &pass_oper, NULL);
}
