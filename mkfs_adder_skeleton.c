#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>

#define BS 4096u
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12

// File/directory mode constants
#define S_IFDIR 0040000    // directory
#define S_IFREG 0100000    // regular file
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

// Helper function to find next free inode
uint32_t find_free_inode(uint8_t *inode_bitmap, uint32_t inode_count) {
    for (uint32_t i = 1; i <= inode_count; i++) { // start from 1, skip root
        uint32_t byte_idx = (i - 1) / 8;
        uint32_t bit_idx = (i - 1) % 8;
        if (!(inode_bitmap[byte_idx] & (1 << bit_idx))) {
            return i;
        }
    }
    return 0; // no free inode
}

// Helper function to find next free data block
uint32_t find_free_data_block(uint8_t *data_bitmap, uint32_t data_blocks) {
    for (uint32_t i = 0; i < data_blocks; i++) {
        uint32_t byte_idx = i / 8;
        uint32_t bit_idx = i % 8;
        if (!(data_bitmap[byte_idx] & (1 << bit_idx))) {
            return i;
        }
    }
    return 0xFFFFFFFF; // no free data block
}

// Helper function to mark inode as allocated
void mark_inode_allocated(uint8_t *inode_bitmap, uint32_t inode_num) {
    uint32_t byte_idx = (inode_num - 1) / 8;
    uint32_t bit_idx = (inode_num - 1) % 8;
    inode_bitmap[byte_idx] |= (1 << bit_idx);
}

// Helper function to mark data block as allocated
void mark_data_block_allocated(uint8_t *data_bitmap, uint32_t block_num) {
    uint32_t byte_idx = block_num / 8;
    uint32_t bit_idx = block_num % 8;
    data_bitmap[byte_idx] |= (1 << bit_idx);
}

int main(int argc, char *argv[]) {
    crc32_init();
    
    // Parse command line arguments
    char *input_path = NULL;
    char *output_path = NULL;
    char *file_to_add = NULL;
    
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            input_path = argv[++i];
        } else if (strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
            output_path = argv[++i];
        } else if (strcmp(argv[i], "--file") == 0 && i + 1 < argc) {
            file_to_add = argv[++i];
        }
    }
    
    // Validate arguments
    if (!input_path || !output_path || !file_to_add) {
        fprintf(stderr, "Usage: %s --input <input.img> --output <output.img> --file <filename>\n", argv[0]);
        return 1;
    }
    
    // Check if file to add exists
    struct stat file_stat;
    if (stat(file_to_add, &file_stat) != 0) {
        perror("File to add not found");
        return 1;
    }
    
    if (!S_ISREG(file_stat.st_mode)) {
        fprintf(stderr, "Error: Only regular files are supported\n");
        return 1;
    }
    
    // Open input filesystem image
    FILE *input_fp = fopen(input_path, "rb");
    if (!input_fp) {
        perror("Failed to open input image");
        return 1;
    }
    
    // Read and validate superblock
    superblock_t sb;
    if (fread(&sb, 1, sizeof(superblock_t), input_fp) != sizeof(superblock_t)) {
        perror("Failed to read superblock");
        fclose(input_fp);
        return 1;
    }
    
    if (sb.magic != 0x4D565346) {
        fprintf(stderr, "Error: Invalid filesystem magic\n");
        fclose(input_fp);
        return 1;
    }
    
    // Calculate how many blocks the file will need
    uint64_t file_size = file_stat.st_size;
    uint32_t blocks_needed = (file_size + BS - 1) / BS; // ceiling division
    
    if (blocks_needed > DIRECT_MAX) {
        fprintf(stderr, "Error: File too large (max %d blocks)\n", DIRECT_MAX);
        fclose(input_fp);
        return 1;
    }
    
    // Read entire filesystem into memory for easier manipulation
    fseek(input_fp, 0, SEEK_END);
    long fs_size = ftell(input_fp);
    fseek(input_fp, 0, SEEK_SET);
    
    uint8_t *fs_data = malloc(fs_size);
    if (!fs_data) {
        perror("Failed to allocate memory for filesystem");
        fclose(input_fp);
        return 1;
    }
    
    if (fread(fs_data, 1, fs_size, input_fp) != (size_t)fs_size) {
        perror("Failed to read filesystem");
        free(fs_data);
        fclose(input_fp);
        return 1;
    }
    fclose(input_fp);
    
    // Get pointers to filesystem structures
    superblock_t *sb_ptr = (superblock_t *)fs_data;
    uint8_t *inode_bitmap = fs_data + sb_ptr->inode_bitmap_start * BS;
    uint8_t *data_bitmap = fs_data + sb_ptr->data_bitmap_start * BS;
    uint8_t *inode_table = fs_data + sb_ptr->inode_table_start * BS;
    uint8_t *data_region = fs_data + sb_ptr->data_region_start * BS;
    
    // Find free inode
    uint32_t new_inode_num = find_free_inode(inode_bitmap, sb_ptr->inode_count);
    if (new_inode_num == 0) {
        fprintf(stderr, "Error: No free inodes\n");
        free(fs_data);
        return 1;
    }
    
    // Find free data blocks for the file
    uint32_t data_blocks[DIRECT_MAX];
    for (uint32_t i = 0; i < blocks_needed; i++) {
        data_blocks[i] = find_free_data_block(data_bitmap, sb_ptr->data_region_blocks);
        if (data_blocks[i] == 0xFFFFFFFF) {
            fprintf(stderr, "Error: Not enough free data blocks\n");
            free(fs_data);
            return 1;
        }
        mark_data_block_allocated(data_bitmap, data_blocks[i]);
    }
    
    // Create new inode for the file
    inode_t *new_inode = (inode_t *)(inode_table + (new_inode_num - 1) * INODE_SIZE);
    memset(new_inode, 0, INODE_SIZE);
    
    time_t now = time(NULL);
    new_inode->mode = S_IFREG;
    new_inode->links = 1;
    new_inode->uid = 0;
    new_inode->gid = 0;
    new_inode->size_bytes = file_size;
    new_inode->atime = now;
    new_inode->mtime = now;
    new_inode->ctime = now;
    
    // Set direct block pointers
    for (uint32_t i = 0; i < blocks_needed; i++) {
        new_inode->direct[i] = sb_ptr->data_region_start + data_blocks[i];
    }
    for (uint32_t i = blocks_needed; i < DIRECT_MAX; i++) {
        new_inode->direct[i] = 0;
    }
    
    new_inode->reserved_0 = 0;
    new_inode->reserved_1 = 0;
    new_inode->reserved_2 = 0;
    new_inode->proj_id = 4; // Project ID
    new_inode->uid16_gid16 = 0;
    new_inode->xattr_ptr = 0;
    
    // Mark inode as allocated
    mark_inode_allocated(inode_bitmap, new_inode_num);
    
    // Read file data and write to data blocks
    FILE *file_fp = fopen(file_to_add, "rb");
    if (!file_fp) {
        perror("Failed to open file to add");
        free(fs_data);
        return 1;
    }
    
    for (uint32_t i = 0; i < blocks_needed; i++) {
        uint8_t *block_ptr = data_region + data_blocks[i] * BS;
        size_t bytes_to_read = (i == blocks_needed - 1) ? 
            (file_size - i * BS) : BS;
        
        if (fread(block_ptr, 1, bytes_to_read, file_fp) != bytes_to_read) {
            perror("Failed to read file data");
            fclose(file_fp);
            free(fs_data);
            return 1;
        }
        
        // Zero pad if partial block
        if (bytes_to_read < BS) {
            memset(block_ptr + bytes_to_read, 0, BS - bytes_to_read);
        }
    }
    fclose(file_fp);
    
    // Add directory entry to root directory
    uint8_t *root_data_block = data_region; // first data block is root directory
    dirent64_t *entries = (dirent64_t *)root_data_block;
    
    // Extract just the filename (basename) from the path
    char *filename = strrchr(file_to_add, '/');
    if (filename == NULL) {
        filename = file_to_add; // no path separator found
    } else {
        filename++; // skip the '/'
    }
    
    // Check if filename already exists in root directory
    for (int i = 0; i < (int)(BS / sizeof(dirent64_t)); i++) {
        if (entries[i].inode_no != 0 && strcmp(entries[i].name, filename) == 0) {
            fprintf(stderr, "Error: File '%s' already exists in root directory\n", filename);
            free(fs_data);
            return 1;
        }
    }
    
    // Find empty directory entry
    int entry_idx = -1;
    for (int i = 0; i < (int)(BS / sizeof(dirent64_t)); i++) {
        if (entries[i].inode_no == 0) {
            entry_idx = i;
            break;
        }
    }
    
    if (entry_idx == -1) {
        fprintf(stderr, "Error: Root directory is full\n");
        free(fs_data);
        return 1;
    }
    
    // Create directory entry
    memset(&entries[entry_idx], 0, sizeof(dirent64_t));
    entries[entry_idx].inode_no = new_inode_num;
    entries[entry_idx].type = 1; // file
    
    // Extract just the filename (basename) from the path
    char *filename = strrchr(file_to_add, '/');
    if (filename == NULL) {
        filename = file_to_add; // no path separator found
    } else {
        filename++; // skip the '/'
    }
    
    strncpy(entries[entry_idx].name, filename, 58);
    entries[entry_idx].name[57] = '\0'; // ensure null termination
    
    // Update root inode link count (as per specification)
    inode_t *root_inode = (inode_t *)inode_table; // root is first inode
    root_inode->links++;
    root_inode->mtime = now;
    
    // Finalize checksums
    inode_crc_finalize(new_inode);
    inode_crc_finalize(root_inode);
    dirent_checksum_finalize(&entries[entry_idx]);
    superblock_crc_finalize(sb_ptr);
    
    // Write output filesystem
    FILE *output_fp = fopen(output_path, "wb");
    if (!output_fp) {
        perror("Failed to create output image");
        free(fs_data);
        return 1;
    }
    
    if (fwrite(fs_data, 1, fs_size, output_fp) != (size_t)fs_size) {
        perror("Failed to write output image");
        fclose(output_fp);
        free(fs_data);
        return 1;
    }
    
    fclose(output_fp);
    free(fs_data);
    
    printf("Successfully added file '%s' to filesystem\n", file_to_add);
    printf("New inode: %u, File size: %lu bytes, Blocks used: %u\n", 
           new_inode_num, file_size, blocks_needed);
    
    return 0;
}