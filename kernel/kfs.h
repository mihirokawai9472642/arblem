#pragma once

// Kernel filesystem interface, built on kernel/bcache.c and inc/fs.h.

#include "fs.h"

struct file;
struct fs_inode;

// Mount the filesystem by reading and validating the superblock at block 1.
// Returns 0 on success, -1 if no valid filesystem is found.
int fs_init(void);

// Return 1 if a valid filesystem is mounted, 0 otherwise.
int fs_mounted(void);

// Copy the mounted superblock into *out. Returns 0, or -ERR_IO if unmounted.
int fs_super_info(struct fs_super *out);

// Resolve path (absolute "/a/b" or relative to root "a/b") and return a
// referenced in-memory inode in *out. Release it with fs_iput().
// Returns 0, or a negative -ERR_* code.
int fs_lookup(const char *path, struct fs_inode **out);

// Drop one reference to ip, freeing its blocks and on-disk inode if no
// references and no directory links remain.
void fs_iput(struct fs_inode *ip);

// Read type and byte size of ip into *type and *size (either may be 0).
// Returns 0, or a negative -ERR_* code.
int fs_stat(struct fs_inode *ip, unsigned short *type, unsigned int *size);

// Read up to len bytes from ip starting at offset off into kernel buffer dst.
// Returns the number of bytes read (>= 0), or a negative -ERR_*.
long fs_read(struct fs_inode *ip, unsigned int off, void *dst,
             unsigned int len);

// Create a new file (FS_TYPE_FILE) or directory (FS_TYPE_DIR) at path.
// Returns the new inode number (> 0), or a negative -ERR_* code.
int fs_create(const char *path, unsigned short type);

// Remove the file or empty directory at path. If references remain open,
// freeing the inode and its blocks is deferred until the last reference drops.
// Returns 0, or a negative -ERR_* code.
int fs_unlink(const char *path);

// Open path with flags (O_RDONLY, O_WRONLY, O_RDWR, O_CREAT, O_TRUNC) and
// return a struct file with ref = 1 in *out. Returns 0, or a negative -ERR_*.
int fs_open(const char *path, unsigned int flags, struct file **out);
