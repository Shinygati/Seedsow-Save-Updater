#include "installed.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define INSTALLED_ROOT "sdmc:/switch/seedsow-save-updater/installed"

static int valid_id(const char *id) {
    if (!*id) return 0;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++)
        if (!isalnum(*p) && *p != '-') return 0;
    return 1;
}

static int valid_version(const char *version) {
    size_t len = strlen(version);
    if (!len || len >= 64) return 0;
    for (const unsigned char *p = (const unsigned char *)version; *p; p++)
        if (!isgraph(*p) || *p == '"' || *p == '\\') return 0;
    return 1;
}

static int valid_hash(const char hash[65]) {
    if (strlen(hash) != 64) return 0;
    for (int i = 0; i < 64; i++) if (!isxdigit((unsigned char)hash[i])) return 0;
    return 1;
}

static int make_dir(const char *path) {
    if (!mkdir(path, 0777)) return 0;
    struct stat st;
    return errno == EEXIST && !stat(path, &st) && S_ISDIR(st.st_mode) ? 0 : -1;
}

static int json_field(const char *json, const char *key, char *out, size_t out_size) {
    char search[80];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *p = strstr(json, search);
    if (!p) return -1;
    p += strlen(search);
    while (isspace((unsigned char)*p)) p++;
    if (*p++ != ':') return -1;
    while (isspace((unsigned char)*p)) p++;
    if (*p++ != '"') return -1;
    size_t len = 0;
    while (*p && *p != '"') {
        if (*p == '\\' || (unsigned char)*p < 32 || len + 1 >= out_size) return -1;
        out[len++] = *p++;
    }
    if (*p != '"') return -1;
    out[len] = '\0';
    return 0;
}

static int installed_load_json(const char *id, char version[64], char hash[65]) {
    char path[512];
    snprintf(path, sizeof(path), INSTALLED_ROOT "/%s.json", id);
    FILE *in = fopen(path, "r");
    if (!in) return -1;
    char json[256];
    size_t len = fread(json, 1, sizeof(json) - 1, in);
    json[len] = '\0';
    int ok = len && fgetc(in) == EOF && !ferror(in) &&
             json_field(json, "version", version, 64) == 0 &&
             json_field(json, "sha256", hash, 65) == 0 &&
             valid_version(version) && valid_hash(hash);
    if (fclose(in)) ok = 0;
    return ok ? 0 : -1;
}

static int installed_load_legacy(const char *id, char version[64], char hash[65]) {
    char path[512];
    snprintf(path, sizeof(path), INSTALLED_ROOT "/%s.txt", id);
    FILE *in = fopen(path, "r");
    if (!in) return -1;
    char line[256], extra;
    int ok = fgets(line, sizeof(line), in) &&
             sscanf(line, "%63s %64s %c", version, hash, &extra) == 2 &&
             valid_version(version) && valid_hash(hash);
    if (fclose(in)) ok = 0;
    return ok ? 0 : -1;
}

static int installed_load(const char *id, char version[64], char hash[65]) {
    if (!valid_id(id)) return -1;
    return installed_load_json(id, version, hash) == 0 ||
           installed_load_legacy(id, version, hash) == 0 ? 0 : -1;
}

int installed_matches(const char *id, const char *version, const char hash[65]) {
    char installed_version[64], installed_hash[65];
    return installed_load(id, installed_version, installed_hash) == 0 &&
           !strcmp(installed_version, version) && !strcmp(installed_hash, hash);
}

int installed_store(const char *id, const char *version, const char hash[65]) {
    if (!valid_id(id) || !valid_version(version) || !valid_hash(hash)) return -1;
    if (make_dir("sdmc:/switch") ||
        make_dir("sdmc:/switch/seedsow-save-updater") || make_dir(INSTALLED_ROOT)) return -1;
    char path[512], temp[516];
    snprintf(path, sizeof(path), INSTALLED_ROOT "/%s.json", id);
    snprintf(temp, sizeof(temp), "%s.tmp", path);
    FILE *out = fopen(temp, "w");
    if (!out) return -1;
    int ok = fprintf(out, "{\n  \"version\": \"%s\",\n  \"sha256\": \"%s\"\n}\n", version, hash) > 0;
    if (fclose(out)) ok = 0;
    if (ok && rename(temp, path)) ok = 0;
    if (!ok) unlink(temp);
    return ok ? 0 : -1;
}
