#define FUSE_USE_VERSION 31 // Defines the API version we are using
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <stdio.h>
#include <string.h>

#include <stdio.h>

static const char *file_path = "/hello.txt";
static const char *file_content = "Hello, World from FUSE!\n";

static int hello_getattr(const char *path, struct stat *stbuf,
                         struct fuse_file_info *fi) {
  (void)fi;
  memset(stbuf, 0, sizeof(struct stat));

  // If requesting the root directory '/'
  if (strcmp(path, "/") == 0) {
    stbuf->st_mode = S_IFDIR | 0755; // Directory with rwxr-xr-x permissions
    stbuf->st_nlink = 2;             // Directories have at least 2 links
    return 0;
  }
  // If requesting our virtual file '/hello.txt'
  else if (strcmp(path, file_path) == 0) {
    stbuf->st_mode = S_IFREG | 0444; // Regular file with r--r--r-- permissions
    stbuf->st_nlink = 1;
    stbuf->st_size =
        strlen(file_content); // Tell the system how large the file is
    return 0;
  }

  return -ENOENT; // Return 'File not found' error for anything else
}

static int hello_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                         off_t offset, struct fuse_file_info *fi,
                         enum fuse_readdir_flags flags) {
  (void)offset;
  (void)fi;
  (void)flags;

  // We only support reading the root directory
  if (strcmp(path, "/") != 0) {
    return -ENOENT;
  }

  // Fill standard directory structures
  filler(buf, ".", NULL, 0, 0);  // Current directory
  filler(buf, "..", NULL, 0, 0); // Parent directory

  // Add our virtual file to the directory listing (stripping the leading '/')
  filler(buf, file_path + 1, NULL, 0, 0);

  return 0;
}

static int hello_open(const char *path, struct fuse_file_info *fi) {
  if (strcmp(path, file_path) != 0) {
    return -ENOENT;
  }

  // Ensure the file is being opened in read-only mode
  if ((fi->flags & O_ACCMODE) != O_RDONLY) {
    return -EACCES;
  }

  return 0;
}

static int hello_read(const char *path, char *buf, size_t size, off_t offset,
                      struct fuse_file_info *fi) {
  (void)fi;
  if (strcmp(path, file_path) != 0) {
    return -ENOENT;
  }

  size_t len = strlen(file_content);
  if (offset >= len) {
    return 0; // End of file (EOF)
  }

  // If the read offset + requested size goes past the EOF, truncate size
  if (offset + size > len) {
    size = len - offset;
  }

  // Copy the virtual file's contents into the buffer provided by FUSE
  memcpy(buf, file_content + offset, size);

  return size; // Return the number of bytes read
}

static const struct fuse_operations hello_oper = {
    .getattr = hello_getattr,
    .readdir = hello_readdir,
    .open = hello_open,
    .read = hello_read,
};

int main(int argc, char *argv[]) {
  printf("Hello, World\n");

  return fuse_main(argc, argv, &hello_oper, NULL);
}
