#include "cache.h"
#include <mbedtls/sha256.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int cache_valid_commit(const char *commit) {
    if (strlen(commit) != 40) return 0;
    for (int i = 0; i < 40; i++) if (!isxdigit((unsigned char)commit[i])) return 0;
    return 1;
}

static int safe_name(const char *name) {
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..") || strpbrk(name, "/\\:")) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) if (*p < 32) return 0;
    return 1;
}

static void digest(const Buf *file, char hex[65]) {
    unsigned char hash[32];
    mbedtls_sha256(file->buf, file->len, hash, 0);
    for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", hash[i]);
    hex[64] = 0;
}

static int make_dir(const char *path) {
    if (!mkdir(path, 0777)) return 0;
    struct stat st;
    return errno == EEXIST && !stat(path, &st) && S_ISDIR(st.st_mode) ? 0 : -1;
}

int cache_load(const char *commit, char names[][128], Buf *files, int *count) {
    *count = 0;
    if (!cache_valid_commit(commit)) return -1;
    char path[512], line[256];
    snprintf(path, sizeof(path), CACHE_ROOT "/%s/index.txt", commit);
    FILE *index = fopen(path, "rb");
    if (!index) return -1;
    int expected_count = 0; char header_extra;
    int ok = fgets(line, sizeof(line), index) &&
             sscanf(line, "Seedsow cache v1 %d%c", &expected_count, &header_extra) == 2 &&
             header_extra == '\n' && expected_count > 0 && expected_count <= CACHE_MAX_FILES;
    while (ok && fgets(line, sizeof(line), index)) {
        char expected[65], name[128], extra;
        size_t size;
        if (*count >= CACHE_MAX_FILES || sscanf(line, "%64s %zu %127[^\n]%c", expected, &size, name, &extra) != 4 ||
            extra != '\n' || strlen(expected) != 64 || !safe_name(name) || !size || size > CACHE_MAX_FILE) { ok = 0; break; }
        for (int i = 0; i < *count; i++) if (!strcmp(names[i], name)) ok = 0;
        if (!ok) break;
        snprintf(path, sizeof(path), CACHE_ROOT "/%s/files/%s", commit, name);
        FILE *in = fopen(path, "rb");
        if (!in) { ok = 0; break; }
        Buf file = {malloc(size), size, size};
        ok = file.buf && fread(file.buf, 1, size, in) == size && fgetc(in) == EOF && !ferror(in);
        if (fclose(in)) ok = 0;
        char actual[65];
        if (ok) { digest(&file, actual); ok = !strcmp(expected, actual); }
        if (!ok) { free(file.buf); break; }
        strcpy(names[*count], name);
        files[(*count)++] = file;
    }
    if (ferror(index) || *count != expected_count) ok = 0;
    fclose(index);
    if (!ok) {
        for (int i = 0; i < *count; i++) { free(files[i].buf); files[i] = (Buf){0}; }
        *count = 0;
    }
    return ok ? 0 : -1;
}

int cache_store(const char *commit, const char names[][128], const Buf *files, int count) {
    if (!cache_valid_commit(commit) || count <= 0 || count > CACHE_MAX_FILES) return -1;
    char folder[256], path[512], temp[512], index_path[512];
    if (make_dir("sdmc:/switch") || make_dir("sdmc:/switch/Seedsow-Save-Updater") || make_dir(CACHE_ROOT)) return -1;
    snprintf(folder, sizeof(folder), CACHE_ROOT "/%s", commit);
    if (make_dir(folder)) return -1;
    snprintf(path, sizeof(path), "%s/files", folder);
    if (make_dir(path)) return -1;
    snprintf(index_path, sizeof(index_path), "%s/index.txt", folder);
    /* Invalidate an incomplete or corrupt cache before replacing its files. */
    if (unlink(index_path) && errno != ENOENT) return -1;
    snprintf(temp, sizeof(temp), "%s/index.tmp", folder);
    FILE *index = fopen(temp, "wb");
    if (!index) return -1;
    int ok = fprintf(index, "Seedsow cache v1 %d\n", count) > 0;
    for (int i = 0; ok && i < count; i++) {
        if (!safe_name(names[i]) || !files[i].buf || !files[i].len || files[i].len > CACHE_MAX_FILE) { ok = 0; break; }
        snprintf(path, sizeof(path), "%s/files/%.127s", folder, names[i]);
        FILE *out = fopen(path, "wb");
        if (!out) { ok = 0; break; }
        ok = fwrite(files[i].buf, 1, files[i].len, out) == files[i].len;
        if (fclose(out)) ok = 0;
        char hex[65]; digest(&files[i], hex);
        if (ok && fprintf(index, "%s %zu %s\n", hex, files[i].len, names[i]) < 0) ok = 0;
    }
    if (fclose(index)) ok = 0;
    if (ok && rename(temp, index_path)) ok = 0;
    return ok ? 0 : -1;
}

/* Delete only the flat files created by this cache format. Unexpected
   directories or symlinks cause cleanup to stop for that commit. */
static int remove_commit(const char *commit) {
    char folder[256], path[512];
    snprintf(folder, sizeof(folder), CACHE_ROOT "/%s/files", commit);
    struct stat st;
    if (lstat(folder, &st) || !S_ISDIR(st.st_mode)) return -1;
    DIR *dir = opendir(folder);
    if (!dir) return -1;
    int ok = 1;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (!safe_name(entry->d_name)) { ok = 0; break; }
        snprintf(path, sizeof(path), "%s/%s", folder, entry->d_name);
        if (lstat(path, &st) || !S_ISREG(st.st_mode) || unlink(path)) { ok = 0; break; }
    }
    closedir(dir);
    if (!ok || rmdir(folder)) return -1;
    snprintf(folder, sizeof(folder), CACHE_ROOT "/%s", commit);
    const char *markers[] = {"index.txt", "index.tmp"};
    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/%s", folder, markers[i]);
        if (unlink(path) && errno != ENOENT) return -1;
    }
    return rmdir(folder);
}

int cache_prune(const char *keep_commit) {
    if (!cache_valid_commit(keep_commit)) return -1;
    DIR *dir = opendir(CACHE_ROOT);
    if (!dir) return -1;
    struct dirent *entry; int ok = 1;
    while ((entry = readdir(dir))) {
        if (cache_valid_commit(entry->d_name) && strcmp(entry->d_name, keep_commit)) {
            char path[256]; struct stat st;
            snprintf(path, sizeof(path), CACHE_ROOT "/%s", entry->d_name);
            if (lstat(path, &st) || !S_ISDIR(st.st_mode) || remove_commit(entry->d_name)) ok = 0;
        }
    }
    closedir(dir);
    return ok ? 0 : -1;
}
