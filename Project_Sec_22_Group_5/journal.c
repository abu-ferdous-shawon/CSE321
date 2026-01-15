#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>

#define BLOCK_SIZE 4096
#define JOURNAL_MAGIC 0x4A524E4C   
#define REC_DATA   1
#define REC_COMMIT 2

#define JOURNAL_START 1
#define JOURNAL_BLOCKS 16
#define JOURNAL_SIZE (JOURNAL_BLOCKS * BLOCK_SIZE)

#define INODE_BITMAP_BLOCK 17
#define INODE_TABLE_START  19
#define ROOT_DIR_BLOCK     21



struct journal_header {
    uint32_t magic;
    uint32_t nbytes_used;
};

struct rec_header {
    uint16_t type;
    uint16_t size;
};

struct data_record {
    struct rec_header hdr;
    uint32_t block_no;
    uint8_t data[BLOCK_SIZE];
};

struct commit_record {
    struct rec_header hdr;
};

struct inode {
    uint16_t type;
    uint16_t links;
    uint32_t size;
    uint32_t direct[8];
    uint32_t ctime;
    uint32_t mtime;
    uint8_t pad[128 - 48];
};

struct dirent {
    uint32_t inode;
    char name[28];
};



static int fsfd;



void read_block(uint32_t block, void *buf) {
    lseek(fsfd, block * BLOCK_SIZE, SEEK_SET);
    read(fsfd, buf, BLOCK_SIZE);
}

void write_block(uint32_t block, void *buf) {
    lseek(fsfd, block * BLOCK_SIZE, SEEK_SET);
    write(fsfd, buf, BLOCK_SIZE);
}

void read_journal(uint32_t offset, void *buf, uint32_t size) {
    lseek(fsfd, JOURNAL_START * BLOCK_SIZE + offset, SEEK_SET);
    read(fsfd, buf, size);
}

void write_journal(uint32_t offset, void *buf, uint32_t size) {
    lseek(fsfd, JOURNAL_START * BLOCK_SIZE + offset, SEEK_SET);
    write(fsfd, buf, size);
}



void journal_init() {
    struct journal_header jh;
    read_journal(0, &jh, sizeof(jh));

    if (jh.magic != JOURNAL_MAGIC) {
        jh.magic = JOURNAL_MAGIC;
        jh.nbytes_used = sizeof(jh);
        write_journal(0, &jh, sizeof(jh));
        fsync(fsfd);
    }
}

void journal_append(void *rec, uint32_t size) {
    struct journal_header jh;
    read_journal(0, &jh, sizeof(jh));

    if (jh.nbytes_used + size > JOURNAL_SIZE) {
        printf("Journal full. Please run `journal install`.\n");
        exit(1);
    }

    write_journal(jh.nbytes_used, rec, size);
    jh.nbytes_used += size;
    write_journal(0, &jh, sizeof(jh));
}



void cmd_create(char *name) {
    journal_init();

    uint8_t ibitmap[BLOCK_SIZE];
    uint8_t itable[BLOCK_SIZE * 2];
    uint8_t rootdir[BLOCK_SIZE];

    read_block(INODE_BITMAP_BLOCK, ibitmap);
    read_block(INODE_TABLE_START, itable);
    read_block(INODE_TABLE_START + 1, itable + BLOCK_SIZE);
    read_block(ROOT_DIR_BLOCK, rootdir);

    int inum = -1;
    for (int i = 1; i < 64; i++) {
        if (!(ibitmap[i / 8] & (1 << (i % 8)))) {
            inum = i;
            ibitmap[i / 8] |= (1 << (i % 8));
            break;
        }
    }

    if (inum < 0) {
        printf("No free inode\n");
        exit(1);
    }

    struct inode *inodes = (struct inode *)itable;
    struct inode *in = &inodes[inum];

    memset(in, 0, sizeof(*in));
    in->type = 1;
    in->links = 1;
    in->ctime = in->mtime = time(NULL);

    struct dirent *d = (struct dirent *)rootdir;
    for (int i = 2; i < BLOCK_SIZE / sizeof(struct dirent); i++) {
        if (d[i].inode == 0) {
            d[i].inode = inum;
            strncpy(d[i].name, name, 27);
            d[i].name[27] = '\0';
            break;
        }
    }

    struct inode *root = &inodes[0];
    root->size += sizeof(struct dirent);
    root->mtime = time(NULL);

    struct data_record dr;
    dr.hdr.type = REC_DATA;
    dr.hdr.size = sizeof(dr);

    dr.block_no = INODE_BITMAP_BLOCK;
    memcpy(dr.data, ibitmap, BLOCK_SIZE);
    journal_append(&dr, dr.hdr.size);

    dr.block_no = INODE_TABLE_START;
    memcpy(dr.data, itable, BLOCK_SIZE);
    journal_append(&dr, dr.hdr.size);

    dr.block_no = INODE_TABLE_START + 1;
    memcpy(dr.data, itable + BLOCK_SIZE, BLOCK_SIZE);
    journal_append(&dr, dr.hdr.size);

    dr.block_no = ROOT_DIR_BLOCK;
    memcpy(dr.data, rootdir, BLOCK_SIZE);
    journal_append(&dr, dr.hdr.size);

    struct commit_record cr;
    cr.hdr.type = REC_COMMIT;
    cr.hdr.size = sizeof(cr);
    journal_append(&cr, cr.hdr.size);

    fsync(fsfd);
    printf("Created file '%s' (inode %d)\n", name, inum);
}


void cmd_install() {
    struct journal_header jh;
    read_journal(0, &jh, sizeof(jh));

    if (jh.magic != JOURNAL_MAGIC) {
        printf("No journal found\n");
        exit(1);
    }

    uint8_t txbuf[16][BLOCK_SIZE];
    uint32_t txblk[16];
    int txcount = 0;

    uint32_t off = sizeof(jh);
    while (off < jh.nbytes_used) {
        struct rec_header rh;
        read_journal(off, &rh, sizeof(rh));
        if (rh.type == REC_DATA) {
            struct data_record dr;
            read_journal(off, &dr, rh.size);
            memcpy(txbuf[txcount], dr.data, BLOCK_SIZE);
            txblk[txcount++] = dr.block_no;
        }

        if (rh.type == REC_COMMIT) {
            for (int i = 0; i < txcount; i++) {
                write_block(txblk[i], txbuf[i]);
            }
            txcount = 0;
        }

        off += rh.size;
    }

    jh.nbytes_used = sizeof(jh);
    write_journal(0, &jh, sizeof(jh));
    fsync(fsfd);

    printf("Journal installed successfully\n");
}



int main(int argc, char *argv[]) {
    if (argc < 2) {
        printf("usage: journal create <name> | journal install\n");
        return 1;
    }

    fsfd = open("vsfs.img", O_RDWR);
    if (fsfd < 0) {
        perror("open");
        return 1;
    }

    if (!strcmp(argv[1], "create")) {
        if (argc < 3) {
            printf("usage: journal create <name>\n");
            return 1;
        }
        cmd_create(argv[2]);
    } else if (!strcmp(argv[1], "install")) {
        cmd_install();
    } else {
        printf("unknown command\n");
    }

    close(fsfd);
    return 0;
}

