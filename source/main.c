#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>
#include <curl/curl.h>
#include <mbedtls/sha256.h>
#include <zlib.h>
#include "gui.h"
#include "config.h"
#include "cache.h"
#include "installed.h"

/* ---------- logging ---------- */
static FILE *g_log = NULL;
#define LOG(...) do { if (g_log) { fprintf(g_log, __VA_ARGS__); fflush(g_log); } } while(0)

/* ---------- limits ---------- */
#define DEMO_ID     0x010042d022aea000ULL
#define FULL_ID     0x0100ee5021c9e000ULL
#define MAX_FILE    (512 * 1024)          /* per Lua module */
#define MAX_FILES   16
#define MAX_ZIP     (32 * 1024 * 1024)    /* 32 MB for kaiHEN ZIP / GitLab archive */
#define MAX_JSON    (64 * 1024)

/* Populated from the zip archive at the selected commit. */
#define MAX_REMOTE_FILES 256
static char lua_modules[MAX_REMOTE_FILES][128];
static int module_count;

/* Artemis release files — all written to save:/ root */
#define MAX_COMMON_FILES 16
static const char *const artemis_filenames[] = { ARTEMIS_FILES, NULL };
static const char *common_filenames[MAX_COMMON_FILES + 1];
static Buf downloaded_common[MAX_COMMON_FILES];
static int common_count;

/* ---------- curl helpers ---------- */
static Buf downloaded_modules[MAX_REMOTE_FILES];
static char save_error[256];
static CURL *download_client;
static char download_error[256];
static char http_proxy[512];

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n'))
        *--end = '\0';
    return s;
}

static void load_proxy_config(void) {
    FILE *config = fopen("sdmc:/switch/seedsow-save-updater/config.ini", "r");
    if (!config) {
        LOG("proxy: direct connection\n");
        return;
    }
    char line[1024];
    while (fgets(line, sizeof(line), config)) {
        char *entry = trim(line);
        if (!*entry || *entry == '#' || *entry == ';') continue;
        char *equals = strchr(entry, '=');
        if (!equals) continue;
        *equals = '\0';
        char *key = trim(entry);
        char *value = trim(equals + 1);
        if (strcmp(key, "proxy")) continue;
        if (strlen(value) < sizeof(http_proxy)) {
            strcpy(http_proxy, value);
            LOG("proxy: %s\n", http_proxy[0] ? "enabled" : "disabled");
        } else {
            LOG("proxy: configured URL is too long\n");
        }
    }
    fclose(config);
}

static void clear_common(void) {
    for (int i = 0; i < MAX_COMMON_FILES; i++) {
        free(downloaded_common[i].buf);
        downloaded_common[i] = (Buf){0};
    }
    common_count = 0;
}

static void clear_downloads(void) {
    for (int i = 0; i < MAX_REMOTE_FILES; i++) {
        free(downloaded_modules[i].buf);
        downloaded_modules[i] = (Buf){0};
    }
    module_count = 0;
    clear_common();
}

static int save_failure(const char *operation, const char *path, int error) {
    snprintf(save_error, sizeof(save_error), "%s %s: %s (errno %d)",
             operation, path, strerror(error), error);
    LOG("%s\n", save_error);
    return -1;
}

static size_t cb_write(void *p, size_t sz, size_t n, void *ud) {
    Buf *b = (Buf *)ud;
    size_t add = sz * n;
    if (add > b->cap - b->len) return 0;
    memcpy(b->buf + b->len, p, add);
    b->len += add;
    return add;
}

typedef struct { size_t *now; size_t *total; } ProgCtx;

static int cb_progress(void *ud, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)ut; (void)un;
    if (gui_poll_cancel()) return 1;
    ProgCtx *c = (ProgCtx *)ud;
    *c->now   = (size_t)dn;
    *c->total = (size_t)dt;
    gui_download(*c->now, *c->total);
    return 0;
}

static int fetch(const char *url, Buf *out) {
    download_error[0] = '\0';
    if (!download_client) download_client = curl_easy_init();
    CURL *c = download_client;
    if (!c) { snprintf(download_error, sizeof(download_error), "Could not allocate an HTTPS connection"); return -1; }
    /* Reset options while retaining libcurl's connection and DNS caches. */
    curl_easy_reset(c);
    char error_buffer[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, error_buffer);
    curl_easy_setopt(c, CURLOPT_URL, url);
    if (http_proxy[0]) curl_easy_setopt(c, CURLOPT_PROXY, http_proxy);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "seedsow-save-injector/1.0");
    size_t now = 0, total = 0;
    ProgCtx pc = {&now, &total};
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, cb_progress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &pc);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    for (int attempt = 0; attempt < 3; attempt++) {
        out->len = 0;
        error_buffer[0] = '\0';
        LOG("fetch attempt %d: %s\n", attempt + 1, url);
        CURLcode res = curl_easy_perform(c);
        long http = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
        LOG("fetch result: curlcode=%d http=%ld bytes=%zu\n", (int)res, http, out->len);
        if (res == CURLE_OK && http >= 200 && http < 300) return 0;
        if (gui_cancelled()) return -1;
        if (res == CURLE_WRITE_ERROR)
            snprintf(download_error, sizeof(download_error), "Response exceeded the %zu-byte download buffer", out->cap);
        else if (res != CURLE_OK)
            snprintf(download_error, sizeof(download_error), "HTTPS error %d: %.210s", (int)res,
                     error_buffer[0] ? error_buffer : curl_easy_strerror(res));
        else
            snprintf(download_error, sizeof(download_error), "Server returned HTTP %ld%s", http,
                     http == 429 ? " (request rate limit)" : "");
        LOG("%s\n", download_error);
        int transient = http == 429 || http == 502 || http == 503 || http == 504 ||
                        res == CURLE_COULDNT_CONNECT || res == CURLE_OPERATION_TIMEDOUT ||
                        res == CURLE_RECV_ERROR || res == CURLE_SEND_ERROR || res == CURLE_GOT_NOTHING;
        if (!transient || attempt == 2) return -1;
        curl_off_t retry_after = 0;
        curl_easy_getinfo(c, CURLINFO_RETRY_AFTER, &retry_after);
        /* Respect longer server cooldowns by reporting them instead of
           retrying before the server allows another request. */
        if (retry_after > 60) {
            snprintf(download_error, sizeof(download_error), "HTTP %ld: server asks to retry after %lld seconds", http, (long long)retry_after);
            return -1;
        }
        int seconds = retry_after > 0 ? (int)retry_after : (http == 429 ? 15 : 2) * (attempt + 1);
        LOG("Retrying after %d seconds\n", seconds);
        for (int tick = 0; tick < seconds * 10; tick++) {
            if (gui_poll_cancel()) return -1;
            svcSleepThread(100000000);
        }
    }
    return -1;
}

/* ---------- simple JSON field extraction ---------- */
static int json_str(const char *json, const char *key, char *out, size_t outsz) {
    char search[128];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *p = strstr(json, search);
    if (!p) return -1;
    p += strlen(search);
    while (*p == ' ' || *p == ':' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    if (*p != '"') return -1;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < outsz) {
        if (*p == '\\') return -1;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return *p == '"' ? 0 : -1;
}

static int json_asset_url(const char *json, const char *key, char *out, size_t outsz) {
    char search[64];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *p = json;
    while ((p = strstr(p, search)) != NULL) {
        p += strlen(search);
        while (*p == ' ' || *p == '\t') p++;
        if (*p != ':') { p++; continue; }
        p++;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '"') continue;
        p++;
        size_t i = 0;
        while (*p && *p != '"' && i + 1 < outsz) out[i++] = *p++;
        out[i] = '\0';
        if (i > 4 && strcmp(out + i - 4, ".zip") == 0) return 0;
        out[0] = '\0';
    }
    return -1;
}

static int json_release_commit(const char *json, char out[64]) {
    const char *commit = strstr(json, "\"commit\"");
    return commit ? json_str(commit, "id", out, 64) : -1;
}

/* Extract sha256 hex from "digest":"sha256:<hex>" */
static int json_digest(const char *json, char out_hex[65]) {
    const char *p = strstr(json, "\"digest\"");
    if (!p) return -1;
    p += 8;
    while (*p == ' ' || *p == ':') p++;
    if (*p != '"') return -1;
    p++;
    if (strncmp(p, "sha256:", 7) == 0) p += 7;
    size_t i = 0;
    while (*p && *p != '"' && i < 64) out_hex[i++] = *p++;
    out_hex[i] = '\0';
    return (i == 64) ? 0 : -1;
}

/* ---------- directory creation ---------- */
static int mkdirs(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (size_t i = 1; i <= len; i++) {
        if (tmp[i] == '/' || i == len) {
            char save = tmp[i]; tmp[i] = '\0';
            mkdir(tmp, 0777);
            tmp[i] = save;
        }
    }
    return 0;
}

/* ---------- ZIP parsing (store + deflate) ---------- */
#define ZIP_LOCAL_SIG  0x04034b50u
#define ZIP_DATA_DESC  0x08074b50u

static u32 u16le(const u8 *p) { return p[0] | ((u32)p[1] << 8); }
static u32 u32le(const u8 *p) { return p[0] | ((u32)p[1]<<8) | ((u32)p[2]<<16) | ((u32)p[3]<<24); }

/* Extract flat lua/ entries from a GitLab release asset into memory. */
static int zip_extract_lua(const u8 *zip, size_t zip_len) {
    size_t pos = 0;

    while (pos + 30 <= zip_len) {
        u32 sig = u32le(zip + pos);
        if (sig != ZIP_LOCAL_SIG) break;

        u16 flags    = u16le(zip + pos + 6);
        u16 method   = u16le(zip + pos + 8);
        u32 crc32val = u32le(zip + pos + 14);
        u32 csize    = u32le(zip + pos + 18);
        u32 usize    = u32le(zip + pos + 22);
        u16 fnlen    = u16le(zip + pos + 26);
        u16 exlen    = u16le(zip + pos + 28);
        pos += 30;

        if (pos + fnlen > zip_len) break;
        char name[512] = {0};
        size_t copy = fnlen < sizeof(name) - 1 ? fnlen : sizeof(name) - 1;
        memcpy(name, zip + pos, copy);
        name[copy] = '\0';
        pos += fnlen + exlen;

        if (pos + csize > zip_len) break;
        const u8 *data = zip + pos;
        pos += csize;

        /* If data descriptor follows, read actual sizes */
        if (flags & 0x0008) {
            if (pos + 16 <= zip_len && u32le(zip + pos) == ZIP_DATA_DESC) {
                crc32val = u32le(zip + pos + 4);
                csize    = u32le(zip + pos + 8);
                usize    = u32le(zip + pos + 12);
                pos += 16;
            } else if (pos + 12 <= zip_len) {
                crc32val = u32le(zip + pos);
                csize    = u32le(zip + pos + 4);
                usize    = u32le(zip + pos + 8);
                pos += 12;
            }
        }
        (void)crc32val;

        /* Skip directories */
        if (!name[0] || name[strlen(name) - 1] == '/') continue;

        const char *filename = !strncmp(name, "lua/", 4) ? name + 4 : NULL;
        if (!filename) {
            const char *lua_seg = strstr(name, "/lua/");
            if (lua_seg) filename = lua_seg + 5;
        }
        if (!filename) continue;
        if (!filename[0]) continue;
        /* Only plain .lua files — no subdirectory separators */
        if (strchr(filename, '/') || strchr(filename, '\\')) continue;
        /* Must end with .lua */
        size_t flen = strlen(filename);
        if (flen < 5 || strcmp(filename + flen - 4, ".lua") != 0) continue;
        /* Reject path-unsafe names */
        if (strpbrk(filename, ":\"")) continue;

        /* Check for duplicate */
        int dup = 0;
        for (int i = 0; i < module_count; i++) {
            if (!strcmp(lua_modules[i], filename)) { dup = 1; break; }
        }
        if (dup) continue;

        if (module_count >= MAX_REMOTE_FILES) return -1;

        /* Decompress into a fresh buffer */
        u8 *out_buf = NULL;
        size_t out_len = 0;
        if (method == 0) {
            /* stored */
            out_buf = (u8 *)malloc(usize ? usize : 1);
            if (!out_buf) return -1;
            memcpy(out_buf, data, usize);
            out_len = usize;
        } else if (method == 8) {
            /* deflate (raw) */
            out_buf = (u8 *)malloc(usize + 1);
            if (!out_buf) return -1;
            z_stream zs;
            memset(&zs, 0, sizeof(zs));
            zs.next_in   = (Bytef *)data;
            zs.avail_in  = (uInt)csize;
            zs.next_out  = out_buf;
            zs.avail_out = (uInt)usize;
            if (inflateInit2(&zs, -15) != Z_OK) { free(out_buf); return -1; }
            int r = inflate(&zs, Z_FINISH);
            inflateEnd(&zs);
            if (r != Z_STREAM_END && r != Z_BUF_ERROR) { free(out_buf); return -1; }
            out_len = zs.total_out;
        } else {
            /* unsupported compression — skip */
            continue;
        }

        snprintf(lua_modules[module_count], sizeof(lua_modules[0]), "%s", filename);
        downloaded_modules[module_count].buf = out_buf;
        downloaded_modules[module_count].len = out_len;
        downloaded_modules[module_count].cap = out_len;
        module_count++;

        LOG("zip_extract_lua: extracted %s (%zu bytes)\n", filename, out_len);
    }

    return module_count > 0 ? 0 : -1;
}

static int zip_extract_artemis(const u8 *zip, size_t zip_len) {
    size_t pos = 0;
    common_count = 0;
    while (pos + 30 <= zip_len) {
        u32 sig = u32le(zip + pos);
        if (sig != ZIP_LOCAL_SIG) break;

        u16 flags    = u16le(zip + pos + 6);
        u16 method   = u16le(zip + pos + 8);
        u32 csize    = u32le(zip + pos + 18);
        u32 usize    = u32le(zip + pos + 22);
        u16 fnlen    = u16le(zip + pos + 26);
        u16 exlen    = u16le(zip + pos + 28);
        pos += 30;

        if (pos + fnlen > zip_len || fnlen >= 128) break;
        char name[128] = {0};
        memcpy(name, zip + pos, fnlen);
        pos += fnlen + exlen;
        if (pos + csize > zip_len) break;
        const u8 *data = zip + pos;
        pos += csize;

        if (flags & 0x0008) {
            if (pos + 16 <= zip_len && u32le(zip + pos) == ZIP_DATA_DESC) {
                csize = u32le(zip + pos + 8);
                usize = u32le(zip + pos + 12);
                pos += 16;
            } else if (pos + 12 <= zip_len) {
                csize = u32le(zip + pos + 4);
                usize = u32le(zip + pos + 8);
                pos += 12;
            }
        }

        int file_index = -1;
        for (int i = 0; artemis_filenames[i]; i++) {
            if (!strcmp(name, artemis_filenames[i])) { file_index = i; break; }
        }
        if (file_index < 0) continue;
        int duplicate = 0;
        for (int i = 0; i < common_count; i++)
            if (!strcmp(common_filenames[i], name)) duplicate = 1;
        if (duplicate) continue;
        if (!usize || usize > MAX_FILE || common_count >= MAX_COMMON_FILES) return -1;

        u8 *out_buf = (u8 *)malloc(usize);
        if (!out_buf) return -1;
        size_t out_len = 0;
        if (method == 0) {
            if (csize != usize) { free(out_buf); return -1; }
            memcpy(out_buf, data, usize);
            out_len = usize;
        } else if (method == 8) {
            z_stream zs;
            memset(&zs, 0, sizeof(zs));
            zs.next_in   = (Bytef *)data;
            zs.avail_in  = (uInt)csize;
            zs.next_out  = out_buf;
            zs.avail_out = (uInt)usize;
            if (inflateInit2(&zs, -15) != Z_OK) { free(out_buf); return -1; }
            int r = inflate(&zs, Z_FINISH);
            out_len = zs.total_out;
            inflateEnd(&zs);
            if (r != Z_STREAM_END || out_len != usize) { free(out_buf); return -1; }
        } else {
            free(out_buf);
            continue;
        }

        common_filenames[common_count] = artemis_filenames[file_index];
        downloaded_common[common_count].buf = out_buf;
        downloaded_common[common_count].len = out_len;
        downloaded_common[common_count].cap = out_len;
        common_count++;
        LOG("artemis release: extracted %s (%zu bytes)\n", name, out_len);
    }
    return common_count == ARTEMIS_FILE_COUNT ? 0 : -1;
}

/* Extract lua/ entries from a zip and write them to SD card (kaiHEN flow). */
static int zip_extract(const u8 *zip, size_t zip_len, int skip_hbmenu) {
    size_t pos = 0;
    int extracted = 0;
    while (pos + 30 <= zip_len) {
        u32 sig = u32le(zip + pos);
        if (sig != ZIP_LOCAL_SIG) break;

        u16 flags    = u16le(zip + pos + 6);
        u16 method   = u16le(zip + pos + 8);
        u32 crc32val = u32le(zip + pos + 14);  /* may be 0 if data descriptor follows */
        u32 csize    = u32le(zip + pos + 18);
        u32 usize    = u32le(zip + pos + 22);
        u16 fnlen    = u16le(zip + pos + 26);
        u16 exlen    = u16le(zip + pos + 28);
        pos += 30;

        if (pos + fnlen > zip_len) break;
        char name[512] = {0};
        size_t copy = fnlen < sizeof(name) - 1 ? fnlen : sizeof(name) - 1;
        memcpy(name, zip + pos, copy);
        name[copy] = '\0';
        pos += fnlen + exlen;

        if (pos + csize > zip_len) break;
        const u8 *data = zip + pos;
        pos += csize;

        /* If data descriptor follows, read actual sizes */
        if (flags & 0x0008) {
            if (pos + 16 <= zip_len && u32le(zip + pos) == ZIP_DATA_DESC) {
                crc32val = u32le(zip + pos + 4);
                csize    = u32le(zip + pos + 8);
                usize    = u32le(zip + pos + 12);
                pos += 16;
            } else if (pos + 12 <= zip_len) {
                crc32val = u32le(zip + pos);
                csize    = u32le(zip + pos + 4);
                usize    = u32le(zip + pos + 8);
                pos += 12;
            }
        }
        (void)crc32val;

        /* Skip directories */
        if (name[strlen(name) - 1] == '/') continue;

        /* Only process sdcard/ entries */
        if (strncmp(name, "sdcard/", 7) != 0) continue;
        const char *rel = name + 7;  /* relative to SD root */
        if (!*rel) continue;

        /* Optionally skip hbmenu.nro */
        if (skip_hbmenu && strcmp(rel, "hbmenu.nro") == 0) continue;

        /* Skip unwanted top-level dirs */
        if (strncmp(rel, "licenses/", 9) == 0) continue;
        if (strcmp(rel, "bootstrap.bin") == 0) continue;

        char dest[512];
        snprintf(dest, sizeof(dest), "sdmc:/%s", rel);

        /* Create parent directory */
        char parent[512];
        snprintf(parent, sizeof(parent), "%s", dest);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) {
            *slash = '\0';
            mkdirs(parent);
        }

        /* Decompress or store */
        u8 *out_buf = NULL;
        size_t out_len = 0;
        if (method == 0) {
            /* stored */
            out_buf = (u8 *)malloc(usize);
            if (!out_buf) return -1;
            memcpy(out_buf, data, usize);
            out_len = usize;
        } else if (method == 8) {
            /* deflate (raw) */
            out_buf = (u8 *)malloc(usize + 1);
            if (!out_buf) return -1;
            z_stream zs;
            memset(&zs, 0, sizeof(zs));
            zs.next_in   = (Bytef *)data;
            zs.avail_in  = (uInt)csize;
            zs.next_out  = out_buf;
            zs.avail_out = (uInt)usize;
            if (inflateInit2(&zs, -15) != Z_OK) { free(out_buf); return -1; }
            int r = inflate(&zs, Z_FINISH);
            inflateEnd(&zs);
            if (r != Z_STREAM_END && r != Z_BUF_ERROR) { free(out_buf); return -1; }
            out_len = zs.total_out;
        } else {
            /* unsupported compression method — skip */
            continue;
        }

        /* Write file */
        FILE *f = fopen(dest, "wb");
        if (f) {
            fwrite(out_buf, 1, out_len, f);
            fclose(f);
            extracted++;
        }
        free(out_buf);
    }
    return extracted;
}

/* ---------- SHA-256 and installed-state helpers ---------- */
static void sha256_hex(const u8 *data, size_t len, char out[65]) {
    unsigned char hash[32];
    mbedtls_sha256(data, len, hash, 0);
    for (int i = 0; i < 32; i++) snprintf(out + i * 2, 3, "%02x", hash[i]);
}

static int sha256_verify(const u8 *data, size_t len, const char *expected_hex) {
    char actual[65];
    sha256_hex(data, len, actual);
    return strcmp(actual, expected_hex) == 0 ? 0 : -1;
}

static void save_content_hash(char out[65]) {
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    for (int i = 0; i < module_count; i++) {
        mbedtls_sha256_update(&ctx, (const unsigned char *)lua_modules[i], strlen(lua_modules[i]) + 1);
        mbedtls_sha256_update(&ctx, (const unsigned char *)&downloaded_modules[i].len, sizeof(downloaded_modules[i].len));
        mbedtls_sha256_update(&ctx, downloaded_modules[i].buf, downloaded_modules[i].len);
    }
    for (int i = 0; i < common_count; i++) {
        mbedtls_sha256_update(&ctx, (const unsigned char *)common_filenames[i], strlen(common_filenames[i]) + 1);
        mbedtls_sha256_update(&ctx, (const unsigned char *)&downloaded_common[i].len, sizeof(downloaded_common[i].len));
        mbedtls_sha256_update(&ctx, downloaded_common[i].buf, downloaded_common[i].len);
    }
    unsigned char hash[32];
    mbedtls_sha256_finish(&ctx, hash);
    mbedtls_sha256_free(&ctx);
    for (int i = 0; i < 32; i++) snprintf(out + i * 2, 3, "%02x", hash[i]);
}

static int confirm_same_version(const char *id, const char *version, const char hash[65]) {
    if (!installed_matches(id, version, hash)) return 1;
    LOG("installed: %s already has version %s with the same hash\n", id, version);
    char question[160];
    snprintf(question, sizeof(question), "The same version (%s) already installed. Overwrite?", version);
    return gui_ask(question, NULL, "Yes", "No") == 1;
}

/* ---------- profile scanning ---------- */
static GuiProfile profiles[8];
static AccountUid profile_uids[8];
static int nprofiles = 0;

static void scan_profiles(void) {
    nprofiles = 0;
    AccountUid uids[8];
    s32 count = 0;
    if (R_FAILED(accountListAllUsers(uids, 8, &count))) return;

    u64 ids[] = {DEMO_ID, FULL_ID};
    int fulls[] = {0, 1};

    for (s32 u = 0; u < count && u < 8 && nprofiles < 8; u++) {
        for (int t = 0; t < 2 && nprofiles < 8; t++) {
            FsSaveDataAttribute attr = {
                .application_id = ids[t],
                .uid = uids[u],
                .save_data_type = FsSaveDataType_Account,
            };
            FsFileSystem fs;
            if (R_FAILED(fsOpenSaveDataFileSystem(&fs, FsSaveDataSpaceId_User, &attr)))
                continue;
            fsFsClose(&fs);

            AccountProfile ap;
            AccountProfileBase apb;
            snprintf(profiles[nprofiles].name, sizeof(profiles[nprofiles].name), "User %d", u + 1);
            if (R_SUCCEEDED(accountGetProfile(&ap, uids[u]))) {
                if (R_SUCCEEDED(accountProfileGet(&ap, NULL, &apb))) {
                    snprintf(profiles[nprofiles].name, sizeof(profiles[nprofiles].name), "%.32s", apb.nickname);
                }
                accountProfileClose(&ap);
            }
            profiles[nprofiles].full = fulls[t];
            profile_uids[nprofiles] = uids[u];
            nprofiles++;
        }
    }
}

/* ---------- write save ---------- */
static void save_installed_id(int profile_idx, char id[64]) {
    const AccountUid *uid = &profile_uids[profile_idx];
    snprintf(id, 64, "save-%016llx-%016llx-%s",
             (unsigned long long)uid->uid[0], (unsigned long long)uid->uid[1],
             profiles[profile_idx].full ? "full" : "demo");
}

static int write_save(int profile_idx, const char *commit_sha) {
    save_error[0] = '\0';
    if (profile_idx < 0 || profile_idx >= nprofiles)
        return save_failure("Select", "profile", EINVAL);
    const GuiProfile *pr = &profiles[profile_idx];
    u64 app_id = pr->full ? FULL_ID : DEMO_ID;

    for (int i = 0; i < module_count; i++) {
        if (!downloaded_modules[i].buf || !downloaded_modules[i].len)
            return save_failure("Missing download", lua_modules[i], ENOENT);
    }
    Result rc = fsdevMountSaveData("save", app_id, profile_uids[profile_idx]);
    if (R_FAILED(rc)) {
        snprintf(save_error, sizeof(save_error), "Save mount failed: 0x%08x", rc);
        LOG("%s\n", save_error);
        return -1;
    }

    /* Downloads stay in memory until the save has been committed. */
    int ok = 1;
    for (int i = 0; i < module_count; i++) {
        char dst[256];
        snprintf(dst, sizeof(dst), "save:/%.127s", lua_modules[i]);

        FILE *out = fopen(dst, "wb");
        if (!out) { save_failure("Open", dst, errno); ok = 0; break; }
        Buf *module = &downloaded_modules[i];
        if (fwrite(module->buf, 1, module->len, out) != module->len) {
            save_failure("Write", dst, errno ? errno : EIO);
            ok = 0;
        }
        if (fclose(out) != 0) {
            if (ok) save_failure("Close", dst, errno ? errno : EIO);
            ok = 0;
        }
        if (!ok) break;
    }

    /* Write common/ files to save:/ root */
    for (int i = 0; ok && i < common_count; i++) {
        char dst[256];
        snprintf(dst, sizeof(dst), "save:/%.127s", common_filenames[i]);
        FILE *out = fopen(dst, "wb");
        if (!out) { save_failure("Open", dst, errno); ok = 0; break; }
        Buf *cf = &downloaded_common[i];
        if (fwrite(cf->buf, 1, cf->len, out) != cf->len) {
            save_failure("Write", dst, errno ? errno : EIO);
            ok = 0;
        }
        if (fclose(out) != 0) {
            if (ok) save_failure("Close", dst, errno ? errno : EIO);
            ok = 0;
        }
    }

    /* Write commit SHA marker */
    if (ok && commit_sha[0]) {
        FILE *f = fopen("save:/seedsow_commit.txt", "w");
        if (!f) { save_failure("Open", "save:/seedsow_commit.txt", errno); ok = 0; }
        else {
            if (fputs(commit_sha, f) == EOF) {
                save_failure("Write", "save:/seedsow_commit.txt", errno ? errno : EIO);
                ok = 0;
            }
            if (fclose(f) != 0) {
                if (ok) save_failure("Close", "save:/seedsow_commit.txt", errno ? errno : EIO);
                ok = 0;
            }
        }
    }

    if (ok) {
        rc = fsdevCommitDevice("save");
        if (R_FAILED(rc)) {
            snprintf(save_error, sizeof(save_error), "Save commit failed: 0x%08x", rc);
            LOG("%s\n", save_error);
            ok = 0;
        }
    }
    fsdevUnmountDevice("save");
    return ok ? 0 : -1;
}

/* ---------- step names ---------- */
static const char *save_steps[GUI_STEP_COUNT] = {
    "Find Seedsow saves", "Download GitLab release", "Fetch Artemis release",
    "", "", "Write and commit save"
};

static const char *kaihen_steps[GUI_STEP_COUNT] = {
    "", "Fetch kaiHEN release", "Download kaiHEN ZIP",
    "Verify SHA-256", "", "Extract to SD card"
};

/* ========== save update flow ========== */
static void run_save_update(void) {
    clear_downloads();
    gui_set_steps(save_steps);

    /* Step 0: scan for saves */
    gui_step(GUI_STEP_PROFILES, GUI_ACTIVE, "Scanning for Seedsow saves\xe2\x80\xa6");
    scan_profiles();
    if (nprofiles == 0) {
        gui_step(GUI_STEP_PROFILES, GUI_FAILED, "No Seedsow Lullaby saves found. Launch the game first.");
        gui_result(0, "No saves found", "Launch Seedsow Lullaby (Demo or Full) at least once to create a save, then run this again.");
        return;
    }
    char found_msg[64];
    snprintf(found_msg, sizeof(found_msg), "Found %d save%s", nprofiles, nprofiles == 1 ? "" : "s");
    gui_step(GUI_STEP_PROFILES, GUI_DONE, found_msg);

    int choice = gui_choose(profiles, nprofiles);
    if (choice < 0) return;

    /* Step 1: resolve the latest GitLab release, then use its cache or asset. */
    gui_step(GUI_STEP_COMMIT, GUI_ACTIVE, "Fetching latest GitLab release\xe2\x80\xa6");
    u8 *json_buf = (u8 *)malloc(MAX_JSON);
    if (!json_buf) {
        gui_step(GUI_STEP_COMMIT, GUI_FAILED, "Out of memory");
        gui_result(0, "Memory error", NULL);
        return;
    }
    Buf jb = {json_buf, 0, MAX_JSON};
    if (fetch(GITLAB_RELEASE_API, &jb) != 0) {
        free(json_buf);
        if (gui_cancelled()) return;
        gui_step(GUI_STEP_COMMIT, GUI_FAILED, "Could not reach GitLab API");
        gui_result(0, "Release request failed", download_error);
        return;
    }
    json_buf[jb.len < MAX_JSON - 1 ? jb.len : MAX_JSON - 1] = '\0';

    char release_version[64] = {0}, asset_url[512] = {0}, commit_sha[64] = {0};
    json_str((char *)json_buf, "tag_name", release_version, sizeof(release_version));
    json_release_commit((char *)json_buf, commit_sha);
    json_asset_url((char *)json_buf, "direct_asset_url", asset_url, sizeof(asset_url));
    free(json_buf);
    if (!release_version[0] || !asset_url[0]) {
        gui_step(GUI_STEP_COMMIT, GUI_FAILED, "No release asset found");
        gui_result(0, "Release error", "Could not find the standalone ZIP in the latest GitLab release.");
        return;
    }
    LOG("gitlab release: version=%s commit=%s asset=%s\n", release_version, commit_sha, asset_url);

    int from_cache = 0;
    if (cache_valid_commit(commit_sha) &&
        cache_load(commit_sha, lua_modules, downloaded_modules, &module_count) == 0) {
        from_cache = 1;
        char cache_msg[96];
        snprintf(cache_msg, sizeof(cache_msg), "%d Lua files from cache (%s)", module_count, release_version);
        gui_step(GUI_STEP_COMMIT, GUI_DONE, cache_msg);
        LOG("cache hit: %d lua files, commit=%s\n", module_count, commit_sha);
    }

    if (!from_cache) {
        gui_step(GUI_STEP_COMMIT, GUI_ACTIVE, "Downloading GitLab release\xe2\x80\xa6");
        u8 *zip_buf = (u8 *)malloc(MAX_ZIP);
        if (!zip_buf) {
            gui_step(GUI_STEP_COMMIT, GUI_FAILED, "Out of memory (need 32 MB)");
            gui_result(0, "Memory error", NULL);
            return;
        }
        Buf zb = {zip_buf, 0, MAX_ZIP};
        if (fetch(asset_url, &zb) != 0 || zb.len < 4) {
            free(zip_buf);
            if (gui_cancelled()) return;
            gui_step(GUI_STEP_COMMIT, GUI_FAILED, "Could not download GitLab release");
            gui_result(0, "Download failed", download_error[0] ? download_error : "Server returned an empty archive");
            return;
        }

        if (zip_extract_lua(zip_buf, zb.len) != 0) {
            free(zip_buf);
            clear_downloads();
            if (gui_cancelled()) return;
            gui_step(GUI_STEP_COMMIT, GUI_FAILED, "No Lua modules found in release archive");
            gui_result(0, "Archive error", "Could not find any lua/*.lua files in the downloaded release archive.");
            return;
        }
        free(zip_buf);

        if (cache_valid_commit(commit_sha) &&
            cache_store(commit_sha, lua_modules, downloaded_modules, module_count) == 0) {
            cache_prune(commit_sha);
            FILE *lc = fopen("sdmc:/switch/seedsow-save-updater/last_commit.txt", "w");
            if (lc) { fputs(commit_sha, lc); fclose(lc); }
            LOG("cache: stored %d files for commit %s\n", module_count, commit_sha);
        }

        char arch_msg[96];
        snprintf(arch_msg, sizeof(arch_msg), "%d Lua files (%s)", module_count, release_version);
        gui_step(GUI_STEP_COMMIT, GUI_DONE, arch_msg);
        LOG("release extracted: %d lua files, version=%s\n", module_count, release_version);
    }

    /* Step 2: extract all Artemis files from the release asset. */
    gui_step(GUI_STEP_DOWNLOAD, GUI_ACTIVE, "Downloading Artemis release\xe2\x80\xa6");
    u8 *artemis_zip = (u8 *)malloc(MAX_ZIP);
    if (!artemis_zip) {
        clear_downloads();
        gui_step(GUI_STEP_DOWNLOAD, GUI_FAILED, "Out of memory");
        gui_result(0, "Memory error", NULL);
        return;
    }
    Buf artemis_buf = {artemis_zip, 0, MAX_ZIP};
    if (fetch(ARTEMIS_RELEASE_ARCHIVE, &artemis_buf) != 0 || artemis_buf.len < 4) {
        free(artemis_zip);
        clear_downloads();
        if (gui_cancelled()) return;
        gui_step(GUI_STEP_DOWNLOAD, GUI_FAILED, "Could not download Artemis release");
        gui_result(0, "Download failed", download_error[0] ? download_error : "Server returned an empty archive");
        return;
    }
    if (zip_extract_artemis(artemis_zip, artemis_buf.len) != 0) {
        free(artemis_zip);
        clear_downloads();
        gui_step(GUI_STEP_DOWNLOAD, GUI_FAILED, "Unsupported Artemis release archive");
        gui_result(0, "Archive error", "The release archive did not contain all required Artemis files. Nothing was written to the save.");
        return;
    }
    free(artemis_zip);
    char artemis_msg[64];
    snprintf(artemis_msg, sizeof(artemis_msg), "%d Artemis files", common_count);
    gui_step(GUI_STEP_DOWNLOAD, GUI_DONE, artemis_msg);
    LOG("artemis: %d files fetched total\n", common_count);

    char save_hash[65], installed_id[64];
    save_content_hash(save_hash);
    save_installed_id(choice, installed_id);
    const char *version = release_version;
    if (!confirm_same_version(installed_id, version, save_hash)) {
        clear_downloads();
        return;
    }

    /* Step 5: write and commit */
    if (gui_poll_cancel()) { clear_downloads(); return; }
    gui_step(GUI_STEP_INSTALL, GUI_ACTIVE, "Writing save\xe2\x80\xa6");
    int write_result = write_save(choice, commit_sha);
    clear_downloads();
    if (write_result != 0) {
        gui_step(GUI_STEP_INSTALL, GUI_FAILED, "Failed to write save files");
        gui_result(0, "Install failed", save_error);
        return;
    }
    if (installed_store(installed_id, version, save_hash) != 0)
        LOG("installed: could not store state for %s\n", installed_id);
    gui_step(GUI_STEP_INSTALL, GUI_DONE, "Save written and committed");
    gui_result(1, "Save updated!",
        "The Lua modules and Artemis files have been written to your Seedsow Lullaby save. Launch the game to run the exploit.");
}

/* ========== kaiHEN update flow ========== */
static void run_kaihen_update(void) {
    gui_set_steps(kaihen_steps);

    /* Step 1: fetch GitHub release metadata */
    gui_step(GUI_STEP_COMMIT, GUI_ACTIVE, "Fetching latest kaiHEN release\xe2\x80\xa6");
    u8 *json_buf = (u8 *)malloc(MAX_JSON);
    if (!json_buf) { gui_step(GUI_STEP_COMMIT, GUI_FAILED, "Out of memory"); gui_result(0, "Memory error", NULL); return; }
    Buf jb = {json_buf, 0, MAX_JSON};
    if (fetch(KAIHEN_RELEASES_API, &jb) != 0) {
        free(json_buf);
        if (gui_cancelled()) return;
        gui_step(GUI_STEP_COMMIT, GUI_FAILED, "Could not reach GitHub API");
        gui_result(0, "Release request failed", download_error);
        return;
    }
    json_buf[jb.len < MAX_JSON - 1 ? jb.len : MAX_JSON - 1] = '\0';

    char tag[64] = {0}, asset_url[512] = {0}, digest_hex[65] = {0};
    json_str((char *)json_buf, "tag_name", tag, sizeof(tag));
    json_asset_url((char *)json_buf, "browser_download_url", asset_url, sizeof(asset_url));
    json_digest((char *)json_buf, digest_hex);
    LOG("kaihen: json bytes=%zu tag='%s' asset_url='%s'\n", jb.len, tag, asset_url);
    free(json_buf);

    if (!asset_url[0]) {
        gui_step(GUI_STEP_COMMIT, GUI_FAILED, "No release asset found");
        gui_result(0, "Release error", "Could not find a downloadable asset in the latest kaiHEN release.");
        return;
    }
    const char *version = tag[0] ? tag : "unknown";
    char tag_msg[80];
    snprintf(tag_msg, sizeof(tag_msg), "Release %s", version);
    gui_step(GUI_STEP_COMMIT, GUI_DONE, tag_msg);

    /* Step 2: download ZIP */
    gui_step(GUI_STEP_DOWNLOAD, GUI_ACTIVE, "Downloading kaiHEN ZIP\xe2\x80\xa6");
    u8 *zip_buf = (u8 *)malloc(MAX_ZIP);
    if (!zip_buf) { gui_step(GUI_STEP_DOWNLOAD, GUI_FAILED, "Out of memory (need 32 MB)"); gui_result(0, "Memory error", NULL); return; }
    Buf zb = {zip_buf, 0, MAX_ZIP};
    if (fetch(asset_url, &zb) != 0 || zb.len < 4) {
        free(zip_buf);
        if (gui_cancelled()) return;
        gui_step(GUI_STEP_DOWNLOAD, GUI_FAILED, "Download failed");
        gui_result(0, "Download failed", download_error[0] ? download_error : "Server returned an incomplete ZIP");
        return;
    }
    char dl_msg[64];
    snprintf(dl_msg, sizeof(dl_msg), "%.1f MB downloaded", zb.len / (1024.0 * 1024.0));
    gui_step(GUI_STEP_DOWNLOAD, GUI_DONE, dl_msg);

    /* Step 3: verify SHA-256 */
    gui_step(GUI_STEP_UNUSED3, GUI_ACTIVE, "Verifying SHA-256\xe2\x80\xa6");
    if (digest_hex[0] && sha256_verify(zip_buf, zb.len, digest_hex) != 0) {
        free(zip_buf);
        gui_step(GUI_STEP_UNUSED3, GUI_FAILED, "SHA-256 mismatch — file may be corrupt");
        gui_result(0, "Verification failed", "The downloaded ZIP did not match the expected SHA-256. It may be corrupt. Try again.");
        return;
    }
    gui_step(GUI_STEP_UNUSED3, GUI_DONE, digest_hex[0] ? "Checksum OK" : "Checksum skipped (no digest in release)");

    char download_hash[65];
    sha256_hex(zip_buf, zb.len, download_hash);
    if (!confirm_same_version("kaihen", version, download_hash)) {
        free(zip_buf);
        return;
    }

    /* Ask about hbmenu.nro */
    int replace_hbmenu = gui_ask("Replace hbmenu.nro?",
                               "The kaiHEN ZIP includes a new hbmenu.nro.\nKeep your current one or replace it?",
                               "Replace", "Keep mine");
    if (replace_hbmenu < 0 || gui_poll_cancel()) { free(zip_buf); return; }
    int skip_hbmenu = !replace_hbmenu;

    /* Step 5: extract */
    gui_step(GUI_STEP_INSTALL, GUI_ACTIVE, "Extracting to SD card\xe2\x80\xa6");
    int n = zip_extract(zip_buf, zb.len, skip_hbmenu);
    free(zip_buf);
    if (n <= 0) {
        gui_step(GUI_STEP_INSTALL, GUI_FAILED, "Extraction failed — no files written");
        gui_result(0, "Extraction failed", "Could not extract any files from the ZIP. The archive may be unsupported.");
        return;
    }
    if (installed_store("kaihen", version, download_hash) != 0)
        LOG("installed: could not store kaiHEN state\n");
    char ext_msg[64];
    snprintf(ext_msg, sizeof(ext_msg), "%d file%s extracted", n, n == 1 ? "" : "s");
    gui_step(GUI_STEP_INSTALL, GUI_DONE, ext_msg);
    gui_result(1, "kaiHEN updated!", "The SD card has been updated. Reboot to apply the new kaiHEN.");
}

/* ========== main ========== */
int main(void) {
    accountInitialize(AccountServiceType_Application);
    socketInitializeDefault();
    nifmInitialize(NifmServiceType_User);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    romfsInit();

    g_log = fopen("sdmc:/seedsow_log.txt", "w");
    LOG("=== seedsow-save-injector started ===\n");
    load_proxy_config();

    gui_init();

    int choice;
    while ((choice = gui_menu()) >= 0) {
        if (choice == 0)
            run_save_update();
        else if (choice == 1)
            run_kaihen_update();
    }

    gui_close();
    romfsExit();
    if (download_client) { curl_easy_cleanup(download_client); download_client = NULL; }
    curl_global_cleanup();
    nifmExit();
    socketExit();
    if (g_log) { fclose(g_log); g_log = NULL; }
    accountExit();
    return 0;
}
