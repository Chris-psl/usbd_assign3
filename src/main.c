#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "io_counter.h"
#include "record.h"
#include "block_records.h"
#include "hp_file.h"
#include "isam.h"

#define VISITED_BITS_BYTES (1024 * 1024) /* 1 MB static bitset -> 8,388,608 heap blocks per window */
#define VISITED_MAX_BLOCKS (VISITED_BITS_BYTES * 8)

static unsigned char visited_bits[VISITED_BITS_BYTES];

static const char *DOMAIN_NAMES[5] = { "id", "firstname", "lastname", "postcode", "city" };
static const int   DOMAIN_LENS[5]  = { 4, 25, 20, 4, 20 };

static bool is_int_domain(int domain) {
    return domain == 0 || domain == 3;
}

static bool parse_int_strict(const char *str, int *out) {
    if (str == NULL || *str == '\0') return false;
    char *end = NULL;
    errno = 0;
    long val = strtol(str, &end, 10);
    if (errno != 0 || end == str || *end != '\0' || val < INT_MIN || val > INT_MAX) {
        return false;
    }
    *out = (int)val;
    return true;
}

static void trim_trailing_ws(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                       s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
}

static void *record_field(Record *rec, int domain) {
    switch (domain) {
        case 0: return &rec->id;
        case 1: return rec->firstname;
        case 2: return rec->lastname;
        case 3: return &rec->postcode;
        case 4: return rec->city;
        default: return NULL;
    }
}

/* Fills the key (either key_int or zero-padded key_str) from the -v argument */
static bool parse_key(const char *str, int domain, void *key) {
    if (is_int_domain(domain)) {
        if (!parse_int_strict(str, (int *)key)) {
            fprintf(stderr, "Error: invalid integer '%s' for '%s'.\n", str, DOMAIN_NAMES[domain]);
            return false;
        }
    } else {
        size_t max_copy = (size_t)DOMAIN_LENS[domain] - 1;
        strncpy((char *)key, str, max_copy);
        ((char *)key)[max_copy] = '\0';
    }
    return true;
}

/* Checks if a record satisfies the query predicate */
static bool record_matches(Record *rec, int domain, int op, const void *key) {
    int cmp;
    void *field = record_field(rec, domain);

    if (is_int_domain(domain)) {
        int a = *(const int *)field;
        int b = *(const int *)key;
        cmp = (a > b) - (a < b);
    } else {
        cmp = strncmp((const char *)field, (const char *)key, (size_t)DOMAIN_LENS[domain]);
    }

    if (op == EQUAL)        return cmp == 0;
    if (op == LESS_THAN)    return cmp < 0;
    if (op == GREATER_THAN) return cmp > 0;
    return false;
}

/* Finds the domain index (0-4) from an index file name ending in "-<domain>.isam" */
static int domain_from_index_name(const char *index_name) {
    size_t name_len = strlen(index_name);
    if (name_len < 5 || strcmp(index_name + name_len - 5, ".isam") != 0) {
        return -1;
    }

    const char *ext  = index_name + name_len - 5;
    const char *dash = strrchr(index_name, '-');
    if (dash == NULL || ext <= dash + 1) {
        return -1;
    }

    size_t len = (size_t)(ext - (dash + 1));
    for (int i = 0; i < 5; i++) {
        if (strlen(DOMAIN_NAMES[i]) == len && strncmp(dash + 1, DOMAIN_NAMES[i], len) == 0) {
            return i;
        }
    }
    return -1;
}

/* Scans a block in the heap file and checks each record against the given criteria */
static bool scan_heap_block(int heap_fd, int block_id, int domain, int op,
                            const void *key, bool count_only, long *matches) {
    Record recs[RECORDS_PER_BLOCK];
    int count = 0;

    if (HP_GetBlockRecords(heap_fd, block_id, recs, &count) != HP_OK) {
        fprintf(stderr, "Error: HP_GetBlockRecords failed for block %d.\n", block_id);
        return false;
    }
    for (int i = 0; i < count; i++) {
        if (record_matches(&recs[i], domain, op, key)) {
            (*matches)++;
            if (!count_only) {
                printRecord(recs[i]);
            }
        }
    }
    return true;
}

/* Modes 1 & 2: Create heap and ISAM files */
static int run_build(const char *input_file, const char *relation, int domain) {
    FILE *fp = NULL;
    int heap_fd = -1, isam_fd = -1, status = EXIT_FAILURE;
    char index_name[512];

    int written = snprintf(index_name, sizeof(index_name), "%s-%s.isam", relation, DOMAIN_NAMES[domain]);
    if (written < 0 || written >= (int)sizeof(index_name)) {
        fprintf(stderr, "Error: index file name too long.\n");
        return EXIT_FAILURE;
    }

    if (input_file != NULL) {
        fp = fopen(input_file, "r");
        if (fp == NULL) {
            perror("fopen");
            return EXIT_FAILURE;
        }
        if (HP_CreateFile(relation) != HP_OK || HP_OpenFile(relation, &heap_fd) != HP_OK) {
            fprintf(stderr, "Error: failed to create/open heap file '%s'.\n", relation);
            goto cleanup;
        }
    } else if (HP_OpenFile(relation, &heap_fd) != HP_OK) {
        fprintf(stderr, "Error: failed to open heap file '%s'.\n", relation);
        goto cleanup;
    }

    if (ISAM_CreateIndex(relation, DOMAIN_NAMES[domain], DOMAIN_LENS[domain]) != ISAM_OK) {
        ISAM_PrintError("ISAM_CreateIndex");
        goto cleanup;
    }
    if (ISAM_OpenIndexFile(index_name, &isam_fd) != ISAM_OK) {
        ISAM_PrintError("ISAM_OpenIndexFile");
        goto cleanup;
    }

    if (fp != NULL) {
        char line[512];
        Record rec;
        while (fgets(line, sizeof(line), fp) != NULL) {
            memset(&rec, 0, sizeof(Record));
            int parsed;
            if (strchr(line, ',') != NULL) {
                parsed = sscanf(line, " %d , %24[^,\r\n] , %19[^,\r\n] , %d , %19[^,\r\n]",
                                &rec.id, rec.firstname, rec.lastname, &rec.postcode, rec.city);
                if (parsed == 5) {
                    trim_trailing_ws(rec.firstname);
                    trim_trailing_ws(rec.lastname);
                    trim_trailing_ws(rec.city);
                }
            } else {
                parsed = sscanf(line, "%d %24s %19s %d %19s",
                                &rec.id, rec.firstname, rec.lastname, &rec.postcode, rec.city);
            }
            if (parsed != 5) {
                continue;
            }
            if (HP_InsertEntry(heap_fd, rec) != HP_OK) {
                fprintf(stderr, "Error: HP_InsertEntry failed.\n");
                goto cleanup;
            }
            int block_count = 0;
            if (BF_GetBlockCounter(heap_fd, &block_count) != BF_OK || block_count < 2) {
                fprintf(stderr, "Error: BF_GetBlockCounter failed.\n");
                goto cleanup;
            }
            int block_id = block_count - 1;
            if (ISAM_InsertEntry(isam_fd, record_field(&rec, domain), &block_id) != ISAM_OK) {
                ISAM_PrintError("ISAM_InsertEntry");
                goto cleanup;
            }
        }
    } else {
        int num_blocks = 0;
        if (BF_GetBlockCounter(heap_fd, &num_blocks) != BF_OK) {
            fprintf(stderr, "Error: BF_GetBlockCounter failed.\n");
            goto cleanup;
        }
        Record recs[RECORDS_PER_BLOCK];
        for (int b = 1; b < num_blocks; b++) {
            int count = 0;
            if (HP_GetBlockRecords(heap_fd, b, recs, &count) != HP_OK) {
                fprintf(stderr, "Error: HP_GetBlockRecords failed for block %d.\n", b);
                goto cleanup;
            }
            for (int i = 0; i < count; i++) {
                int block_id = b;
                if (ISAM_InsertEntry(isam_fd, record_field(&recs[i], domain), &block_id) != ISAM_OK) {
                    ISAM_PrintError("ISAM_InsertEntry");
                    goto cleanup;
                }
            }
        }
    }

    if (ISAM_SortAscending(isam_fd) != ISAM_OK) {
        ISAM_PrintError("ISAM_SortAscending");
        goto cleanup;
    }
    status = EXIT_SUCCESS;

cleanup:
    if (isam_fd >= 0 && ISAM_CloseIndexFile(isam_fd) != ISAM_OK) {
        ISAM_PrintError("ISAM_CloseIndexFile");
        status = EXIT_FAILURE;
    }
    if (heap_fd >= 0 && HP_CloseFile(heap_fd) != HP_OK) {
        fprintf(stderr, "Error: HP_CloseFile failed.\n");
        status = EXIT_FAILURE;
    }
    if (fp != NULL) fclose(fp);
    return status;
}

/* Modes 3a & 3b: Query via ISAM (-x) or sequential heap scan (without -x) */
static int run_query(const char *relation, const char *index_file,
                     int domain, int op, const char *value_str, bool count_only) {
    if (index_file != NULL) {
        int inferred = domain_from_index_name(index_file);
        if (inferred >= 0) domain = inferred;
    }

    int key_int = 0;
    char key_str[32] = {0};
    void *key = is_int_domain(domain) ? (void *)&key_int : (void *)key_str;
    if (!parse_key(value_str, domain, key)) {
        return EXIT_FAILURE;
    }

    int heap_fd = -1, isam_fd = -1, status = EXIT_FAILURE;

    if (HP_OpenFile(relation, &heap_fd) != HP_OK) {
        fprintf(stderr, "Error: failed to open heap file '%s'.\n", relation);
        goto cleanup;
    }

    int num_blocks = 0;
    if (BF_GetBlockCounter(heap_fd, &num_blocks) != BF_OK) {
        fprintf(stderr, "Error: BF_GetBlockCounter failed.\n");
        goto cleanup;
    }

    long matches = 0;
    if (index_file != NULL) {
        if (ISAM_OpenIndexFile(index_file, &isam_fd) != ISAM_OK) {
            ISAM_PrintError("ISAM_OpenIndexFile");
            goto cleanup;
        }

        for (int win_start = 1; win_start < num_blocks; ) {
            int win_len = (num_blocks - win_start > VISITED_MAX_BLOCKS)
                              ? VISITED_MAX_BLOCKS
                              : (num_blocks - win_start);
            int win_end = win_start + win_len;
            memset(visited_bits, 0, (size_t)((win_len + 7) / 8));

            int block_id = -1;
            ISAM_ErrorCode rc;
            while ((rc = ISAM_GetNextEntry(isam_fd, key, op, &block_id)) == ISAM_OK) {
                if (block_id < 1 || block_id >= num_blocks) {
                    fprintf(stderr, "Error: out-of-range block ID %d.\n", block_id);
                    goto cleanup;
                }
                if (block_id < win_start || block_id >= win_end) continue;

                size_t bit = (size_t)(block_id - win_start);
                unsigned char mask = (unsigned char)(1u << (bit & 7u));
                if (visited_bits[bit >> 3] & mask) continue;
                visited_bits[bit >> 3] |= mask;

                if (!scan_heap_block(heap_fd, block_id, domain, op, key, count_only, &matches)) {
                    goto cleanup;
                }
            }
            if (rc != ISAM_EOVAL) {
                ISAM_PrintError("ISAM_GetNextEntry");
                goto cleanup;
            }

            if (win_end >= num_blocks) break;
            win_start = win_end;
        }
    } else {
        for (int b = 1; b < num_blocks; b++) {
            if (!scan_heap_block(heap_fd, b, domain, op, key, count_only, &matches)) {
                goto cleanup;
            }
        }
    }

    if (count_only) {
        printf("%ld\n", matches);
    }
    status = EXIT_SUCCESS;

cleanup:
    if (isam_fd >= 0 && ISAM_CloseIndexFile(isam_fd) != ISAM_OK) {
        ISAM_PrintError("ISAM_CloseIndexFile");
        status = EXIT_FAILURE;
    }
    if (heap_fd >= 0 && HP_CloseFile(heap_fd) != HP_OK) {
        fprintf(stderr, "Error: HP_CloseFile failed.\n");
        status = EXIT_FAILURE;
    }
    return status;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  Create heap + ISAM : %s -i <input.txt> -r <relation> [-d 0..4]\n"
            "  Create ISAM only   : %s -r <relation> [-d 0..4]\n"
            "  Query via ISAM     : %s -r <relation> -x <index.isam> [-o 1..3] -v <val> [-y]\n"
            "  Query via heap     : %s -r <relation> [-d 0..4] [-o 1..3] -v <val> [-y]\n",
            prog, prog, prog, prog);
}

int main(int argc, char *argv[]) {
    const char *input_file = NULL, *relation = NULL;
    const char *index_file = NULL, *value_str = NULL;
    int domain = 0, op = EQUAL, opt;
    bool count_only = false;

    while ((opt = getopt(argc, argv, "i:r:d:x:o:v:y")) != -1) {
        switch (opt) {
            case 'i': input_file = optarg; break;
            case 'r': relation   = optarg; break;
            case 'd':
                if (!parse_int_strict(optarg, &domain)) {
                    print_usage(argv[0]);
                    return EXIT_FAILURE;
                }
                break;
            case 'x': index_file = optarg; break;
            case 'o':
                if (!parse_int_strict(optarg, &op)) {
                    print_usage(argv[0]);
                    return EXIT_FAILURE;
                }
                break;
            case 'v': value_str  = optarg; break;
            case 'y': count_only = true; break;
            default:  print_usage(argv[0]); return EXIT_FAILURE;
        }
    }

    if (relation == NULL || domain < 0 || domain > 4 ||
        (op != EQUAL && op != LESS_THAN && op != GREATER_THAN) ||
        (input_file != NULL && (value_str != NULL || index_file != NULL || count_only)) ||
        (value_str == NULL && (index_file != NULL || count_only))) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (BF_Init(LRU) != BF_OK) {
        fprintf(stderr, "Error: BF_Init failed.\n");
        return EXIT_FAILURE;
    }
    IO_ResetCounter();

    int status;
    if (value_str != NULL) {
        status = run_query(relation, index_file, domain, op, value_str, count_only);
    } else {
        status = run_build(input_file, relation, domain);
    }

    printf(">> Total I/Os: %ld\n", IO_GetCounter());
    ISAM_Close();
    BF_Close();
    return status;
}