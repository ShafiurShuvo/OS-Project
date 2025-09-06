// Build: gcc -O2 -std=c17 -Wall -Wextra mkfs_minivsfs.c -o mkfs_builder
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <assert.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#define BS 4096u               // block size
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12

// File/directory mode constants
#define S_IFDIR 0040000    // directory (octal)
#define S_IFREG 0100000    // regular file (octal)

uint64_t g_random_seed = 0; // This should be replaced by seed value from the CLI.

// below contains some basic structures you need for your project
// you are free to create more structures as you require

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;                 // 0x4D565346
    uint32_t version;               // 1
    uint32_t block_size;            // 4096
    uint64_t total_blocks;          // size_kib * 1024 / 4096
    uint64_t inode_count;           // from CLI
    uint64_t inode_bitmap_start;    // block 1
    uint64_t inode_bitmap_blocks;   // 1
    uint64_t data_bitmap_start;     // block 2
    uint64_t data_bitmap_blocks;    // 1
    uint64_t inode_table_start;     // block 3
    uint64_t inode_table_blocks;    // ceil(inode_count * 128 / 4096)
    uint64_t data_region_start;     // after inode table
    uint64_t data_region_blocks;    // remaining blocks
    uint64_t root_inode;            // 1
    uint64_t mtime_epoch;           // build time
    uint32_t flags;                 // 0
    
    // THIS FIELD SHOULD STAY AT THE END
    // ALL OTHER FIELDS SHOULD BE ABOVE THIS
    uint32_t checksum;            // crc32(superblock[0..4091])
} superblock_t;
#pragma pack(pop)
_Static_assert(sizeof(superblock_t) == 116, "superblock must fit in one block");

#pragma pack(push,1)
typedef struct {
    uint16_t mode;                  // file type and permissions
    uint16_t links;                 // number of links
    uint32_t uid;                   // user ID (0)
    uint32_t gid;                   // group ID (0)
    uint64_t size_bytes;            // size in bytes
    uint64_t atime;                 // access time
    uint64_t mtime;                 // modify time
    uint64_t ctime;                 // create time
    uint32_t direct[12];            // direct block pointers
    uint32_t reserved_0;            // 0
    uint32_t reserved_1;            // 0
    uint32_t reserved_2;            // 0
    uint32_t proj_id;               // group ID
    uint32_t uid16_gid16;           // 0
    uint64_t xattr_ptr;             // 0

    // THIS FIELD SHOULD STAY AT THE END
    // ALL OTHER FIELDS SHOULD BE ABOVE THIS
    uint64_t inode_crc;   // low 4 bytes store crc32 of bytes [0..119]; high 4 bytes 0

} inode_t;
#pragma pack(pop)
_Static_assert(sizeof(inode_t)==INODE_SIZE, "inode size mismatch");

#pragma pack(push,1)
typedef struct {
    uint32_t inode_no;              // inode number (0 if free)
    uint8_t type;                   // 1=file, 2=dir
    char name[58];                  // filename/dirname

    uint8_t  checksum; // XOR of bytes 0..62
} dirent64_t;
#pragma pack(pop)
_Static_assert(sizeof(dirent64_t)==64, "dirent size mismatch");


// ==========================DO NOT CHANGE THIS PORTION=========================
// These functions are there for your help. You should refer to the specifications to see how you can use them.
// ====================================CRC32====================================
uint32_t CRC32_TAB[256];
void crc32_init(void){
    for (uint32_t i=0;i<256;i++){
        uint32_t c=i;
        for(int j=0;j<8;j++) c = (c&1)?(0xEDB88320u^(c>>1)):(c>>1);
        CRC32_TAB[i]=c;
    }
}
uint32_t crc32(const void* data, size_t n){
    const uint8_t* p=(const uint8_t*)data; uint32_t c=0xFFFFFFFFu;
    for(size_t i=0;i<n;i++) c = CRC32_TAB[(c^p[i])&0xFF] ^ (c>>8);
    return c ^ 0xFFFFFFFFu;
}
// ====================================CRC32====================================

// WARNING: CALL THIS ONLY AFTER ALL OTHER SUPERBLOCK ELEMENTS HAVE BEEN FINALIZED
static uint32_t superblock_crc_finalize(superblock_t *sb) {
    sb->checksum = 0;
    uint32_t s = crc32((void *) sb, BS - 4);
    sb->checksum = s;
    return s;
}

// WARNING: CALL THIS ONLY AFTER ALL OTHER SUPERBLOCK ELEMENTS HAVE BEEN FINALIZED
void inode_crc_finalize(inode_t* ino){
    uint8_t tmp[INODE_SIZE]; 
    memcpy(tmp, ino, INODE_SIZE);
    // zero crc area before computing
    memset(&tmp[120], 0, 8);
    uint32_t c = crc32(tmp, 120);
    ino->inode_crc = (uint64_t)c; // low 4 bytes carry the crc
}

// WARNING: CALL THIS ONLY AFTER ALL OTHER SUPERBLOCK ELEMENTS HAVE BEEN FINALIZED
void dirent_checksum_finalize(dirent64_t* de) {
    const uint8_t* p = (const uint8_t*)de;
    uint8_t x = 0;
    for (int i = 0; i < 63; i++) x ^= p[i];   // covers ino(4) + type(1) + name(58)
    de->checksum = x;
}

int main(int argc, char *argv[]) {
    crc32_init();
    
    // Parse command line arguments
    char *image_path = NULL;
    uint32_t size_kib = 0;
    uint32_t inode_count = 0;
    
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) {
            image_path = argv[++i];
        } else if (strcmp(argv[i], "--size-kib") == 0 && i + 1 < argc) {
            size_kib = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--inodes") == 0 && i + 1 < argc) {
            inode_count = atoi(argv[++i]);
        }
    }
    
    // Validate arguments
    if (!image_path || size_kib < 180 || size_kib > 4096 || size_kib % 4 != 0 || 
        inode_count < 128 || inode_count > 512) {
        fprintf(stderr, "Usage: %s --image <output.img> --size-kib <180..4096> --inodes <128..512>\n", argv[0]);
        fprintf(stderr, "size-kib must be multiple of 4\n");
        return 1;
    }
    
    // Calculate filesystem parameters
    uint64_t total_blocks = (uint64_t)size_kib * 1024 / BS;
    uint64_t inode_table_blocks = (inode_count * INODE_SIZE + BS - 1) / BS; // ceiling division
    uint64_t data_region_start = 3 + inode_table_blocks; // superblock + 2 bitmaps + inode table
    uint64_t data_region_blocks = total_blocks - data_region_start;
    
    if (data_region_blocks <= 0) {
        fprintf(stderr, "Error: Not enough space for data region\n");
        return 1;
    }
    
    // Get current time
    time_t now = time(NULL);
    
    // Create superblock
    superblock_t sb = {0};
    sb.magic = 0x4D565346;
    sb.version = 1;
    sb.block_size = BS;
    sb.total_blocks = total_blocks;
    sb.inode_count = inode_count;
    sb.inode_bitmap_start = 1;
    sb.inode_bitmap_blocks = 1;
    sb.data_bitmap_start = 2;
    sb.data_bitmap_blocks = 1;
    sb.inode_table_start = 3;
    sb.inode_table_blocks = inode_table_blocks;
    sb.data_region_start = data_region_start;
    sb.data_region_blocks = data_region_blocks;
    sb.root_inode = ROOT_INO;
    sb.mtime_epoch = now;
    sb.flags = 0;
    
    // Create inode bitmap (mark root inode as allocated)
    uint8_t *inode_bitmap = calloc(1, BS);
    if (!inode_bitmap) {
        perror("Failed to allocate inode bitmap");
        return 1;
    }
    inode_bitmap[0] |= 1; // mark inode 1 (root) as allocated
    
    // Create data bitmap (mark first data block as allocated for root directory)
    uint8_t *data_bitmap = calloc(1, BS);
    if (!data_bitmap) {
        perror("Failed to allocate data bitmap");
        free(inode_bitmap);
        return 1;
    }
    data_bitmap[0] |= 1; // mark first data block as allocated
    
    // Create root inode
    inode_t root_inode = {0};
    root_inode.mode = S_IFDIR;
    root_inode.links = 2; // . and ..
    root_inode.uid = 0;
    root_inode.gid = 0;
    root_inode.size_bytes = BS; // one block for directory entries
    root_inode.atime = now;
    root_inode.mtime = now;
    root_inode.ctime = now;
    root_inode.direct[0] = data_region_start; // first data block
    for (int i = 1; i < DIRECT_MAX; i++) {
        root_inode.direct[i] = 0; // unused
    }
    root_inode.reserved_0 = 0;
    root_inode.reserved_1 = 0;
    root_inode.reserved_2 = 0;
    root_inode.proj_id = 4; // Project ID
    root_inode.uid16_gid16 = 0;
    root_inode.xattr_ptr = 0;
    
    // Create root directory entries (. and ..)
    dirent64_t root_entries[BS / sizeof(dirent64_t)] = {0};
    
    // Entry for "."
    root_entries[0].inode_no = ROOT_INO;
    root_entries[0].type = 2; // directory
    strcpy(root_entries[0].name, ".");
    
    // Entry for ".."
    root_entries[1].inode_no = ROOT_INO;
    root_entries[1].type = 2; // directory
    strcpy(root_entries[1].name, "..");
    
    // Finalize checksums
    superblock_crc_finalize(&sb);
    inode_crc_finalize(&root_inode);
    dirent_checksum_finalize(&root_entries[0]);
    dirent_checksum_finalize(&root_entries[1]);
    
    // Write filesystem to file
    FILE *fp = fopen(image_path, "wb");
    if (!fp) {
        perror("Failed to create image file");
        free(inode_bitmap);
        free(data_bitmap);
        return 1;
    }
    
    // Write superblock
    if (fwrite(&sb, 1, BS, fp) != BS) {
        perror("Failed to write superblock");
        fclose(fp);
        free(inode_bitmap);
        free(data_bitmap);
        return 1;
    }
    
    // Write inode bitmap
    if (fwrite(inode_bitmap, 1, BS, fp) != BS) {
        perror("Failed to write inode bitmap");
        fclose(fp);
        free(inode_bitmap);
        free(data_bitmap);
        return 1;
    }
    
    // Write data bitmap
    if (fwrite(data_bitmap, 1, BS, fp) != BS) {
        perror("Failed to write data bitmap");
        fclose(fp);
        free(inode_bitmap);
        free(data_bitmap);
        return 1;
    }
    
    // Write inode table
    for (uint64_t i = 0; i < inode_table_blocks; i++) {
        uint8_t inode_block[BS] = {0};
        if (i == 0) {
            // First inode block contains root inode
            memcpy(inode_block, &root_inode, INODE_SIZE);
        }
        if (fwrite(inode_block, 1, BS, fp) != BS) {
            perror("Failed to write inode table");
            fclose(fp);
            free(inode_bitmap);
            free(data_bitmap);
            return 1;
        }
    }
    
    // Write data region
    for (uint64_t i = 0; i < data_region_blocks; i++) {
        uint8_t data_block[BS] = {0};
        if (i == 0) {
            // First data block contains root directory entries
            memcpy(data_block, root_entries, sizeof(root_entries));
        }
        if (fwrite(data_block, 1, BS, fp) != BS) {
            perror("Failed to write data region");
            fclose(fp);
            free(inode_bitmap);
            free(data_bitmap);
            return 1;
        }
    }
    
    fclose(fp);
    free(inode_bitmap);
    free(data_bitmap);
    
    printf("Successfully created filesystem image: %s\n", image_path);
    printf("Total blocks: %lu, Inodes: %u, Data blocks: %lu\n", 
           total_blocks, inode_count, data_region_blocks);
    
    return 0;
}
