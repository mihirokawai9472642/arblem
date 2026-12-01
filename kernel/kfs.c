// Simple block-based filesystem on top of kernel/bcache.c.
// All disk writes are write-through via bcache_write.

#include "kfs.h"
#include "bcache.h"
#include "error.h"
#include "file.h"
#include "panic.h"
#include "sleeplock.h"
#include "str.h"
#include "vm.h"

static struct sleeplock fs_lock = SLEEPLOCK_INIT("fs");
static struct fs_super fs_sb;
static int fs_ready;

#define FS_ICACHE_MAX 32

// In-memory inode cache entry, protected by fs_lock.
// ref counts active kernel references (open files, in-flight operations, and
// later per-process cwd). A slot is cleared once ref drops to zero.
struct fs_inode {
    unsigned int inum;       // 0 = unused slot
    int ref;                 // active in-memory references
    int valid;               // 1 if dinode holds a copy from disk
    struct fs_dinode dinode; // cached on-disk inode
};

static struct fs_inode fs_icache[FS_ICACHE_MAX];

static void fs_zero(void *dst, unsigned long len) {
    unsigned char *p = dst;

    for (unsigned long i = 0; i < len; i++) {
        p[i] = 0;
    }
}

static void fs_copy(void *dst, const void *src, unsigned long len) {
    unsigned char *d = dst;
    const unsigned char *s = src;

    for (unsigned long i = 0; i < len; i++) {
        d[i] = s[i];
    }
}

int fs_init(void) {
    struct bcache_buf *b = bcache_get(FS_SUPER_BLOCK);

    if (b == 0) {
        return -1;
    }

    fs_copy(&fs_sb, b->data, sizeof(fs_sb));
    bcache_put(b);

    if (fs_sb.magic != FS_MAGIC || fs_sb.total_blocks == 0 ||
        fs_sb.inode_blocks == 0 || fs_sb.num_inodes <= FS_ROOT_INUM ||
        fs_sb.data_start >= fs_sb.total_blocks ||
        fs_sb.bitmap_block >= fs_sb.total_blocks ||
        fs_sb.inode_start + fs_sb.inode_blocks > fs_sb.total_blocks) {
        return -1;
    }

    fs_ready = 1;

    return 0;
}

int fs_mounted(void) {
    return fs_ready;
}

int fs_super_info(struct fs_super *out) {
    if (!fs_ready) {
        return -ERR_IO;
    }

    fs_copy(out, &fs_sb, sizeof(fs_sb));

    return 0;
}

static int fs_inode_read(unsigned int inum, struct fs_dinode *out) {
    if (inum == 0 || inum >= fs_sb.num_inodes) {
        return -ERR_NOENT;
    }

    unsigned int blk = fs_sb.inode_start + inum / FS_INODES_PER_BLOCK;
    unsigned int idx = inum % FS_INODES_PER_BLOCK;
    struct bcache_buf *b = bcache_get(blk);

    if (b == 0) {
        return -ERR_IO;
    }

    fs_copy(out, b->data + idx * sizeof(struct fs_dinode), sizeof(*out));
    bcache_put(b);

    return 0;
}

static int fs_inode_write(unsigned int inum, const struct fs_dinode *ino) {
    if (inum == 0 || inum >= fs_sb.num_inodes) {
        return -ERR_INVAL;
    }

    unsigned int blk = fs_sb.inode_start + inum / FS_INODES_PER_BLOCK;
    unsigned int idx = inum % FS_INODES_PER_BLOCK;
    struct bcache_buf *b = bcache_get(blk);

    if (b == 0) {
        return -ERR_IO;
    }

    fs_copy(b->data + idx * sizeof(struct fs_dinode), ino, sizeof(*ino));

    int err = bcache_write(b);

    bcache_put(b);

    return err;
}

// Allocate one free data block from the bitmap and zero it on disk.
static int fs_balloc(unsigned int *out_blk) {
    struct bcache_buf *bm = bcache_get(fs_sb.bitmap_block);

    if (bm == 0) {
        return -ERR_IO;
    }

    for (unsigned int b = fs_sb.data_start; b < fs_sb.total_blocks; b++) {
        unsigned int byte = b / 8;
        unsigned char mask = (unsigned char)(1U << (b % 8));

        if (byte >= FS_BLOCK_SIZE) {
            break;
        }

        if ((bm->data[byte] & mask) != 0) {
            continue;
        }

        bm->data[byte] |= mask;

        int err = bcache_write(bm);

        bcache_put(bm);

        if (err < 0) {
            return err;
        }

        struct bcache_buf *db = bcache_get(b);

        if (db == 0) {
            return -ERR_IO;
        }

        fs_zero(db->data, FS_BLOCK_SIZE);
        err = bcache_write(db);
        bcache_put(db);

        if (err < 0) {
            return err;
        }

        *out_blk = b;

        return 0;
    }

    bcache_put(bm);

    return -ERR_NOSPC;
}

static void fs_bfree(unsigned int blk) {
    if (blk < fs_sb.data_start || blk >= fs_sb.total_blocks) {
        return;
    }

    struct bcache_buf *bm = bcache_get(fs_sb.bitmap_block);

    if (bm == 0) {
        return;
    }

    unsigned int byte = blk / 8;
    unsigned char mask = (unsigned char)(1U << (blk % 8));

    if (byte < FS_BLOCK_SIZE) {
        bm->data[byte] &= (unsigned char)~mask;
        bcache_write(bm);
    }

    bcache_put(bm);
}

// Map logical block index idx of ino to an on-disk block number in *out_blk.
// If alloc is non-zero, missing direct or indirect blocks are allocated and
// *dirty is set to 1 whenever ino itself changes.
static int fs_bmap(struct fs_dinode *ino, unsigned int idx, int alloc,
                   unsigned int *out_blk, int *dirty) {
    if (idx < FS_NDIRECT) {
        if (ino->direct[idx] == 0 && alloc) {
            int err = fs_balloc(&ino->direct[idx]);

            if (err < 0) {
                return err;
            }

            *dirty = 1;
        }

        *out_blk = ino->direct[idx];

        return 0;
    }

    unsigned int ind_idx = idx - FS_NDIRECT;

    if (ind_idx >= FS_NINDIRECT) {
        return -ERR_NOSPC;
    }

    if (ino->indirect == 0) {
        if (!alloc) {
            *out_blk = 0;

            return 0;
        }

        int err = fs_balloc(&ino->indirect);

        if (err < 0) {
            return err;
        }

        *dirty = 1;
    }

    struct bcache_buf *ib = bcache_get(ino->indirect);

    if (ib == 0) {
        return -ERR_IO;
    }

    unsigned long entry_off = (unsigned long)ind_idx * sizeof(unsigned int);
    unsigned int blk = 0;

    fs_copy(&blk, ib->data + entry_off, sizeof(blk));

    if (blk == 0 && alloc) {
        int err = fs_balloc(&blk);

        if (err < 0) {
            bcache_put(ib);

            return err;
        }

        fs_copy(ib->data + entry_off, &blk, sizeof(blk));
        err = bcache_write(ib);
        bcache_put(ib);

        if (err < 0) {
            return err;
        }

        *out_blk = blk;

        return 0;
    }

    bcache_put(ib);
    *out_blk = blk;

    return 0;
}

// Write the cached dinode of ip back to disk.
static int fs_inode_flush(struct fs_inode *ip) {
    return fs_inode_write(ip->inum, &ip->dinode);
}

// Free all data and indirect blocks of ip, reset size to 0, and flush.
static int fs_trunc_inode(struct fs_inode *ip) {
    for (unsigned int i = 0; i < FS_NDIRECT; i++) {
        if (ip->dinode.direct[i] != 0) {
            fs_bfree(ip->dinode.direct[i]);
            ip->dinode.direct[i] = 0;
        }
    }

    if (ip->dinode.indirect != 0) {
        struct bcache_buf *ib = bcache_get(ip->dinode.indirect);

        if (ib == 0) {
            return -ERR_IO;
        }

        for (unsigned long i = 0; i < FS_NINDIRECT; i++) {
            unsigned int blk = 0;

            fs_copy(&blk, ib->data + i * sizeof(unsigned int), sizeof(blk));

            if (blk != 0) {
                fs_bfree(blk);
            }
        }

        bcache_put(ib);
        fs_bfree(ip->dinode.indirect);
        ip->dinode.indirect = 0;
    }

    ip->dinode.size = 0;

    return fs_inode_flush(ip);
}

// Look up inum in the in-memory inode cache, loading its dinode from disk on
// first reference. On success, increments ref and stores the entry in *out.
static int fs_iget_locked(unsigned int inum, struct fs_inode **out) {
    if (inum == 0 || inum >= fs_sb.num_inodes) {
        return -ERR_NOENT;
    }

    struct fs_inode *empty = 0;

    for (int i = 0; i < FS_ICACHE_MAX; i++) {
        if (fs_icache[i].ref > 0 && fs_icache[i].inum == inum) {
            fs_icache[i].ref++;
            *out = &fs_icache[i];

            return 0;
        }

        if (empty == 0 && fs_icache[i].ref == 0) {
            empty = &fs_icache[i];
        }
    }

    if (empty == 0) {
        return -ERR_MFILE;
    }

    int err = fs_inode_read(inum, &empty->dinode);

    if (err < 0) {
        return err;
    }

    empty->inum = inum;
    empty->ref = 1;
    empty->valid = 1;
    *out = empty;

    return 0;
}

// Drop one in-memory reference to ip. When the last reference is dropped and
// no directory links remain (nlink == 0), free its data blocks and on-disk
// inode before clearing the cache slot.
static void fs_iput_locked(struct fs_inode *ip) {
    if (ip == 0) {
        return;
    }

    if (ip->ref <= 0) {
        panic("fs_iput: refcount underflow");
    }

    ip->ref--;

    if (ip->ref == 0) {
        if (ip->valid && ip->dinode.type != FS_TYPE_FREE &&
            ip->dinode.nlink == 0) {
            fs_trunc_inode(ip);
            fs_zero(&ip->dinode, sizeof(ip->dinode));
            fs_inode_flush(ip);
        }

        ip->inum = 0;
        ip->valid = 0;
    }
}

static int fs_stat_locked(unsigned int inum, unsigned short *type,
                          unsigned int *size) {
    if (!fs_ready) {
        return -ERR_IO;
    }

    struct fs_inode *ip = 0;
    int err = fs_iget_locked(inum, &ip);

    if (err < 0) {
        return err;
    }

    if (ip->dinode.type == FS_TYPE_FREE) {
        fs_iput_locked(ip);

        return -ERR_NOENT;
    }

    if (type != 0) {
        *type = ip->dinode.type;
    }

    if (size != 0) {
        *size = ip->dinode.size;
    }

    fs_iput_locked(ip);

    return 0;
}

static int fs_trunc_locked(unsigned int inum) {
    if (!fs_ready) {
        return -ERR_IO;
    }

    struct fs_inode *ip = 0;
    int err = fs_iget_locked(inum, &ip);

    if (err < 0) {
        return err;
    }

    err = fs_trunc_inode(ip);
    fs_iput_locked(ip);

    return err;
}

static long fs_read_inode(struct fs_inode *ip, unsigned int off, void *dst,
                          unsigned int len) {
    if (ip->dinode.type == FS_TYPE_FREE) {
        return -ERR_NOENT;
    }

    if (off >= ip->dinode.size || len == 0) {
        return 0;
    }

    if (len > ip->dinode.size - off) {
        len = ip->dinode.size - off;
    }

    unsigned char *out = dst;
    unsigned int done = 0;

    while (done < len) {
        unsigned int cur = off + done;
        unsigned int blk = 0;
        int dirty = 0;
        int err = fs_bmap(&ip->dinode, cur / FS_BLOCK_SIZE, 0, &blk, &dirty);

        if (err < 0) {
            return err;
        }

        unsigned int boff = cur % FS_BLOCK_SIZE;
        unsigned int n = FS_BLOCK_SIZE - boff;

        if (n > len - done) {
            n = len - done;
        }

        if (blk == 0) {
            fs_zero(out + done, n);
        } else {
            struct bcache_buf *b = bcache_get(blk);

            if (b == 0) {
                return -ERR_IO;
            }

            fs_copy(out + done, b->data + boff, n);
            bcache_put(b);
        }

        done += n;
    }

    return (long)done;
}

static long fs_write_inode(struct fs_inode *ip, unsigned int off,
                           const void *src, unsigned int len) {
    if (ip->dinode.type == FS_TYPE_FREE) {
        return -ERR_NOENT;
    }

    unsigned long max_bytes = (unsigned long)FS_MAX_BLOCKS * FS_BLOCK_SIZE;

    if ((unsigned long)off >= max_bytes) {
        return -ERR_NOSPC;
    }

    if ((unsigned long)len > max_bytes - off) {
        len = (unsigned int)(max_bytes - off);
    }

    const unsigned char *in = src;
    unsigned int done = 0;
    int dirty = 0;
    int err = 0;

    while (done < len) {
        unsigned int cur = off + done;
        unsigned int blk = 0;

        err = fs_bmap(&ip->dinode, cur / FS_BLOCK_SIZE, 1, &blk, &dirty);

        if (err < 0) {
            break;
        }

        unsigned int boff = cur % FS_BLOCK_SIZE;
        unsigned int n = FS_BLOCK_SIZE - boff;

        if (n > len - done) {
            n = len - done;
        }

        struct bcache_buf *b = bcache_get(blk);

        if (b == 0) {
            err = -ERR_IO;
            break;
        }

        fs_copy(b->data + boff, in + done, n);
        err = bcache_write(b);
        bcache_put(b);

        if (err < 0) {
            break;
        }

        done += n;
    }

    if (off + done > ip->dinode.size) {
        ip->dinode.size = off + done;
        dirty = 1;
    }

    if (dirty) {
        int ferr = fs_inode_flush(ip);

        if (ferr < 0) {
            return ferr;
        }
    }

    return done > 0 ? (long)done : (long)err;
}

static long fs_read_locked(unsigned int inum, unsigned int off, void *dst,
                           unsigned int len) {
    if (!fs_ready) {
        return -ERR_IO;
    }

    struct fs_inode *ip = 0;
    int err = fs_iget_locked(inum, &ip);

    if (err < 0) {
        return err;
    }

    long n = fs_read_inode(ip, off, dst, len);

    fs_iput_locked(ip);

    return n;
}

static long fs_write_locked(unsigned int inum, unsigned int off,
                            const void *src, unsigned int len) {
    if (!fs_ready) {
        return -ERR_IO;
    }

    struct fs_inode *ip = 0;
    int err = fs_iget_locked(inum, &ip);

    if (err < 0) {
        return err;
    }

    long n = fs_write_inode(ip, off, src, len);

    fs_iput_locked(ip);

    return n;
}

// Extract the next path component from *pp into name. Returns 1 if a component
// was extracted, 0 at end of path, or -ERR_INVAL if the component is too long.
static int fs_path_next(const char **pp, char *name) {
    const char *p = *pp;

    while (*p == '/') {
        p++;
    }

    if (*p == '\0') {
        *pp = p;

        return 0;
    }

    unsigned int len = 0;

    while (*p != '\0' && *p != '/') {
        if (len >= FS_NAME_MAX - 1) {
            return -ERR_INVAL;
        }

        name[len++] = *p++;
    }

    name[len] = '\0';
    *pp = p;

    return 1;
}

static int fs_dir_lookup(unsigned int dir_inum, const char *name,
                         unsigned int *out_off) {
    struct fs_dinode ino;
    int err = fs_inode_read(dir_inum, &ino);

    if (err < 0) {
        return err;
    }

    if (ino.type != FS_TYPE_DIR) {
        return -ERR_NOTDIR;
    }

    struct fs_dirent de;

    for (unsigned int off = 0; off + sizeof(de) <= ino.size;
         off += sizeof(de)) {
        fs_zero(&de, sizeof(de));

        long n = fs_read_locked(dir_inum, off, &de, sizeof(de));

        if (n < 0) {
            return (int)n;
        }

        if (n != (long)sizeof(de)) {
            break;
        }

        if (de.inum != 0 && str_equal(de.name, name)) {
            if (out_off != 0) {
                *out_off = off;
            }

            return (int)de.inum;
        }
    }

    return -ERR_NOENT;
}

static int fs_lookup_locked(const char *path) {
    if (!fs_ready) {
        return -ERR_IO;
    }

    if (path[0] == '\0') {
        return -ERR_NOENT;
    }

    unsigned int cur = FS_ROOT_INUM;
    const char *p = path;
    char name[FS_NAME_MAX];

    for (;;) {
        int r = fs_path_next(&p, name);

        if (r < 0) {
            return r;
        }

        if (r == 0) {
            return (int)cur;
        }

        int next = fs_dir_lookup(cur, name, 0);

        if (next < 0) {
            return next;
        }

        cur = (unsigned int)next;
    }
}

static int fs_ialloc(unsigned short type, struct fs_inode **out) {
    for (unsigned int inum = FS_ROOT_INUM + 1; inum < fs_sb.num_inodes;
         inum++) {
        struct fs_dinode ino;
        int err = fs_inode_read(inum, &ino);

        if (err < 0) {
            return err;
        }

        if (ino.type != FS_TYPE_FREE) {
            continue;
        }

        fs_zero(&ino, sizeof(ino));
        ino.type = type;
        ino.nlink = 1;
        err = fs_inode_write(inum, &ino);

        if (err < 0) {
            return err;
        }

        err = fs_iget_locked(inum, out);

        if (err < 0) {
            fs_zero(&ino, sizeof(ino));
            fs_inode_write(inum, &ino);

            return err;
        }

        return 0;
    }

    return -ERR_NOSPC;
}

// Add (name, child_inum) to directory dir_inum, reusing a freed slot if one
// exists or appending at the end.
static int fs_dir_add(unsigned int dir_inum, const char *name,
                      unsigned int child_inum) {
    struct fs_dinode ino;
    int err = fs_inode_read(dir_inum, &ino);

    if (err < 0) {
        return err;
    }

    if (ino.type != FS_TYPE_DIR) {
        return -ERR_NOTDIR;
    }

    struct fs_dirent de;
    unsigned int slot_off = ino.size;

    for (unsigned int off = 0; off + sizeof(de) <= ino.size;
         off += sizeof(de)) {
        fs_zero(&de, sizeof(de));

        long n = fs_read_locked(dir_inum, off, &de, sizeof(de));

        if (n < 0) {
            return (int)n;
        }

        if (n != (long)sizeof(de)) {
            break;
        }

        if (de.inum == 0) {
            slot_off = off;
            break;
        }
    }

    fs_zero(&de, sizeof(de));
    de.inum = child_inum;
    fs_copy(de.name, name, str_len(name));

    long w = fs_write_locked(dir_inum, slot_off, &de, sizeof(de));

    if (w < 0) {
        return (int)w;
    }

    return w == (long)sizeof(de) ? 0 : -ERR_NOSPC;
}

// Return 1 if directory dir_inum has no entries other than "." and "..",
// 0 if it has other entries, or a negative -ERR_* code on error.
static int fs_dir_empty(unsigned int dir_inum) {
    struct fs_dinode ino;
    int err = fs_inode_read(dir_inum, &ino);

    if (err < 0) {
        return err;
    }

    struct fs_dirent de;

    for (unsigned int off = 0; off + sizeof(de) <= ino.size;
         off += sizeof(de)) {
        fs_zero(&de, sizeof(de));

        long n = fs_read_locked(dir_inum, off, &de, sizeof(de));

        if (n < 0) {
            return (int)n;
        }

        if (n != (long)sizeof(de)) {
            break;
        }

        if (de.inum != 0 && !str_equal(de.name, ".") &&
            !str_equal(de.name, "..")) {
            return 0;
        }
    }

    return 1;
}

// Resolve all path components except the last, storing the parent directory
// inode in *out_parent and the final component name in out_name.
static int fs_lookup_parent(const char *path, unsigned int *out_parent,
                            char *out_name) {
    const char *p = path;
    char cur_name[FS_NAME_MAX];
    int r = fs_path_next(&p, cur_name);

    if (r < 0) {
        return r;
    }

    if (r == 0) {
        return -ERR_INVAL;
    }

    unsigned int cur = FS_ROOT_INUM;

    for (;;) {
        char next_name[FS_NAME_MAX];

        r = fs_path_next(&p, next_name);

        if (r < 0) {
            return r;
        }

        if (r == 0) {
            unsigned short type = 0;
            int err = fs_stat_locked(cur, &type, 0);

            if (err < 0) {
                return err;
            }

            if (type != FS_TYPE_DIR) {
                return -ERR_NOTDIR;
            }

            *out_parent = cur;
            fs_copy(out_name, cur_name, str_len(cur_name) + 1);

            return 0;
        }

        int next = fs_dir_lookup(cur, cur_name, 0);

        if (next < 0) {
            return next;
        }

        cur = (unsigned int)next;
        fs_copy(cur_name, next_name, str_len(next_name) + 1);
    }
}

static int fs_create_locked(const char *path, unsigned short type) {
    if (!fs_ready) {
        return -ERR_IO;
    }

    if (type != FS_TYPE_FILE && type != FS_TYPE_DIR) {
        return -ERR_INVAL;
    }

    unsigned int parent = 0;
    char name[FS_NAME_MAX];
    int err = fs_lookup_parent(path, &parent, name);

    if (err < 0) {
        return err;
    }

    if (str_equal(name, ".") || str_equal(name, "..")) {
        return -ERR_INVAL;
    }

    int existing = fs_dir_lookup(parent, name, 0);

    if (existing >= 0) {
        return -ERR_EXIST;
    }

    if (existing != -ERR_NOENT) {
        return existing;
    }

    struct fs_inode *ip = 0;

    err = fs_ialloc(type, &ip);

    if (err < 0) {
        return err;
    }

    if (type == FS_TYPE_DIR) {
        err = fs_dir_add(ip->inum, ".", ip->inum);

        if (err == 0) {
            err = fs_dir_add(ip->inum, "..", parent);
        }

        if (err < 0) {
            ip->dinode.nlink = 0;
            fs_iput_locked(ip);

            return err;
        }
    }

    err = fs_dir_add(parent, name, ip->inum);

    if (err < 0) {
        ip->dinode.nlink = 0;
        fs_iput_locked(ip);

        return err;
    }

    unsigned int inum = ip->inum;

    fs_iput_locked(ip);

    return (int)inum;
}

static int fs_unlink_locked(const char *path) {
    if (!fs_ready) {
        return -ERR_IO;
    }

    unsigned int parent = 0;
    char name[FS_NAME_MAX];
    int err = fs_lookup_parent(path, &parent, name);

    if (err < 0) {
        return err;
    }

    if (str_equal(name, ".") || str_equal(name, "..")) {
        return -ERR_INVAL;
    }

    unsigned int entry_off = 0;
    int child = fs_dir_lookup(parent, name, &entry_off);

    if (child < 0) {
        return child;
    }

    struct fs_inode *ip = 0;

    err = fs_iget_locked((unsigned int)child, &ip);

    if (err < 0) {
        return err;
    }

    if (ip->dinode.type == FS_TYPE_FREE) {
        fs_iput_locked(ip);

        return -ERR_NOENT;
    }

    if (ip->dinode.type == FS_TYPE_DIR) {
        int empty = fs_dir_empty(ip->inum);

        if (empty < 0) {
            fs_iput_locked(ip);

            return empty;
        }

        if (empty == 0) {
            fs_iput_locked(ip);

            return -ERR_NOTEMPTY;
        }
    }

    struct fs_dirent empty_de;

    fs_zero(&empty_de, sizeof(empty_de));

    long w = fs_write_locked(parent, entry_off, &empty_de, sizeof(empty_de));

    if (w < 0) {
        fs_iput_locked(ip);

        return (int)w;
    }

    if (ip->dinode.nlink > 0) {
        ip->dinode.nlink--;
    }

    err = fs_inode_flush(ip);
    fs_iput_locked(ip);

    return err;
}

#define FS_OPEN_MAX 16
#define FS_IO_CHUNK 128

// Open file description backed by a cached in-memory inode.
struct fs_file {
    struct file file;
    struct fs_inode *ip;
    int in_use;
    unsigned int off;
};

static struct fs_file fs_files[FS_OPEN_MAX];

static long fs_file_read_locked(struct file *f, unsigned long buf,
                                unsigned long len) {
    struct fs_file *ff = f->priv;
    unsigned char kbuf[FS_IO_CHUNK];
    unsigned long done = 0;

    while (done < len) {
        unsigned long n = len - done;

        if (n > FS_IO_CHUNK) {
            n = FS_IO_CHUNK;
        }

        long r = fs_read_inode(ff->ip, ff->off, kbuf, (unsigned int)n);

        if (r < 0) {
            return done > 0 ? (long)done : r;
        }

        if (r == 0) {
            break;
        }

        if (vm_copy_to_user(buf + done, kbuf, (unsigned long)r) != 0) {
            return -ERR_FAULT;
        }

        ff->off += (unsigned int)r;
        done += (unsigned long)r;

        if ((unsigned long)r < n) {
            break;
        }
    }

    return (long)done;
}

static long fs_file_write_locked(struct file *f, unsigned long buf,
                                 unsigned long len) {
    struct fs_file *ff = f->priv;
    unsigned char kbuf[FS_IO_CHUNK];
    unsigned long done = 0;

    while (done < len) {
        unsigned long n = len - done;

        if (n > FS_IO_CHUNK) {
            n = FS_IO_CHUNK;
        }

        if (vm_copy_from_user(kbuf, buf + done, n) != 0) {
            return -ERR_FAULT;
        }

        long w = fs_write_inode(ff->ip, ff->off, kbuf, (unsigned int)n);

        if (w < 0) {
            return done > 0 ? (long)done : w;
        }

        ff->off += (unsigned int)w;
        done += (unsigned long)w;

        if ((unsigned long)w < n) {
            break;
        }
    }

    return (long)done;
}

static long fs_file_read(struct file *f, unsigned long buf, unsigned long len) {
    sleeplock_acquire(&fs_lock);
    long r = fs_file_read_locked(f, buf, len);
    sleeplock_release(&fs_lock);

    return r;
}

static long fs_file_write(struct file *f, unsigned long buf,
                          unsigned long len) {
    sleeplock_acquire(&fs_lock);
    long w = fs_file_write_locked(f, buf, len);
    sleeplock_release(&fs_lock);

    return w;
}

static void fs_file_close(struct file *f) {
    struct fs_file *ff = f->priv;

    sleeplock_acquire(&fs_lock);

    struct fs_inode *ip = ff->ip;

    ff->in_use = 0;
    ff->ip = 0;
    ff->off = 0;
    fs_iput_locked(ip);
    sleeplock_release(&fs_lock);
}

static int fs_open_locked(const char *path, unsigned int flags,
                          struct file **out) {
    if (!fs_ready) {
        return -ERR_IO;
    }

    unsigned int valid_flags = O_WRONLY | O_RDWR | O_CREAT | O_TRUNC;

    if ((flags & ~valid_flags) != 0) {
        return -ERR_INVAL;
    }

    unsigned int mode = flags & 3U;

    if (mode == 3U) {
        return -ERR_INVAL;
    }

    int readable = (mode == O_RDONLY || mode == O_RDWR);
    int writable = (mode == O_WRONLY || mode == O_RDWR);

    if ((flags & O_TRUNC) != 0 && !writable) {
        return -ERR_INVAL;
    }

    int inum = fs_lookup_locked(path);

    if (inum == -ERR_NOENT && (flags & O_CREAT) != 0) {
        inum = fs_create_locked(path, FS_TYPE_FILE);
    }

    if (inum < 0) {
        return inum;
    }

    struct fs_inode *ip = 0;
    int err = fs_iget_locked((unsigned int)inum, &ip);

    if (err < 0) {
        return err;
    }

    if (ip->dinode.type == FS_TYPE_FREE) {
        fs_iput_locked(ip);

        return -ERR_NOENT;
    }

    if (ip->dinode.type == FS_TYPE_DIR &&
        (writable || (flags & O_TRUNC) != 0)) {
        fs_iput_locked(ip);

        return -ERR_ISDIR;
    }

    struct fs_file *ff = 0;

    for (int i = 0; i < FS_OPEN_MAX; i++) {
        if (!fs_files[i].in_use) {
            ff = &fs_files[i];
            break;
        }
    }

    if (ff == 0) {
        fs_iput_locked(ip);

        return -ERR_MFILE;
    }

    if ((flags & O_TRUNC) != 0) {
        err = fs_trunc_inode(ip);

        if (err < 0) {
            fs_iput_locked(ip);

            return err;
        }
    }

    ff->in_use = 1;
    ff->ip = ip;
    ff->off = 0;
    ff->file.ref = 1;
    ff->file.priv = ff;
    ff->file.read = readable ? fs_file_read : 0;
    ff->file.write = writable ? fs_file_write : 0;
    ff->file.close = fs_file_close;

    *out = &ff->file;

    return 0;
}

int fs_stat(unsigned int inum, unsigned short *type, unsigned int *size) {
    sleeplock_acquire(&fs_lock);
    int err = fs_stat_locked(inum, type, size);
    sleeplock_release(&fs_lock);

    return err;
}

int fs_trunc(unsigned int inum) {
    sleeplock_acquire(&fs_lock);
    int err = fs_trunc_locked(inum);
    sleeplock_release(&fs_lock);

    return err;
}

long fs_read(unsigned int inum, unsigned int off, void *dst, unsigned int len) {
    sleeplock_acquire(&fs_lock);
    long r = fs_read_locked(inum, off, dst, len);
    sleeplock_release(&fs_lock);

    return r;
}

long fs_write(unsigned int inum, unsigned int off, const void *src,
              unsigned int len) {
    sleeplock_acquire(&fs_lock);
    long w = fs_write_locked(inum, off, src, len);
    sleeplock_release(&fs_lock);

    return w;
}

int fs_lookup(const char *path) {
    sleeplock_acquire(&fs_lock);
    int r = fs_lookup_locked(path);
    sleeplock_release(&fs_lock);

    return r;
}

int fs_create(const char *path, unsigned short type) {
    sleeplock_acquire(&fs_lock);
    int r = fs_create_locked(path, type);
    sleeplock_release(&fs_lock);

    return r;
}

int fs_unlink(const char *path) {
    sleeplock_acquire(&fs_lock);
    int r = fs_unlink_locked(path);
    sleeplock_release(&fs_lock);

    return r;
}

int fs_open(const char *path, unsigned int flags, struct file **out) {
    sleeplock_acquire(&fs_lock);
    int err = fs_open_locked(path, flags, out);
    sleeplock_release(&fs_lock);

    return err;
}
