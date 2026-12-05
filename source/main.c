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

/* Artemis common/ and seedsow_save/ files — all written to save:/ root */
#define MAX_COMMON_FILES 16
static const char *common_filenames[MAX_COMMON_FILES + 1] = { ARTEMIS_COMMON_FILES, NULL };
static const char *save_filenames[]                       = { ARTEMIS_SAVE_FILES,   NULL };
static Buf downloaded_common[MAX_COMMON_FILES];
static int common_count;

/* ---------- curl helpers ---------- */
static Buf downloaded_modules[MAX_REMOTE_FILES];
static char save_error[256];
static CURL *download_client;
static char download_error[256];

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

/* Find first .zip "browser_download_url" in a GitHub releases JSON blob.
   Format is: "browser_download_url":"https://..." (no spaces around colon) */
static int json_asset_url(const char *json, char *out, size_t outsz) {
    const char *p = json;
    while ((p = strstr(p, "\"browser_download_url\"")) != NULL) {
        p += strlen("\"browser_download_url\"");
        /* skip optional whitespace then exactly one colon */
        while (*p == ' ' || *p == '\t') p++;
        if (*p != ':') { p++; continue; }
        p++;
        /* skip optional whitespace then opening quote */
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '"') continue;
        p++;
        size_t i = 0;
        while (*p && *p != '"' && i + 1 < outsz) out[i++] = *p++;
        out[i] = '\0';
        /* prefer the .zip asset; if not a zip keep looking */
        if (i > 4 && strcmp(out + i - 4, ".zip") == 0) return 0;
        out[0] = '\0';
    }
    return -1;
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

/* Extract lua/ entries from a GitLab repository archive zip into memory.
   The archive has entries like:
     seedsow-semi-untethered-main-<sha>/lua/<filename>.lua
   We populate lua_modules[] with just the filenames and
   downloaded_modules[] with the decompressed file contents.
   commit_sha_out receives the <sha> portion (at least 40 chars).
   Returns 0 on success, -1 on error. */
static int zip_extract_lua(const u8 *zip, size_t zip_len,
                            char commit_sha_out[64]) {
    size_t pos = 0;
    commit_sha_out[0] = '\0';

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

        /* We expect: <prefix>/lua/<filename>.lua
           Find the /lua/ segment. */
        const char *lua_seg = strstr(name, "/lua/");
        if (!lua_seg) continue;

        /* Extract commit SHA from the prefix portion of the first match.
           Prefix format: seedsow-semi-untethered-main-<sha>
           The SHA is after the last '-' before '/lua/'. */
        if (!commit_sha_out[0]) {
            /* Copy prefix up to /lua/ */
            size_t prefix_len = (size_t)(lua_seg - name);
            /* Find last '-' in prefix */
            const char *last_dash = NULL;
            for (size_t i = 0; i < prefix_len; i++) {
                if (name[i] == '-') last_dash = name + i;
            }
            if (last_dash && (last_dash + 1) < lua_seg) {
                size_t sha_len = (size_t)(lua_seg - (last_dash + 1));
                if (sha_len >= 7 && sha_len < 64) {
                    memcpy(commit_sha_out, last_dash + 1, sha_len);
                    commit_sha_out[sha_len] = '\0';
                }
            }
        }

        /* Filename is everything after /lua/ */
        const char *filename = lua_seg + 5; /* skip "/lua/" */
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

/* ---------- SHA-256 verify ---------- */
static int sha256_verify(const u8 *data, size_t len, const char *expected_hex) {
    unsigned char hash[32];
    mbedtls_sha256(data, len, hash, 0);
    char actual[65] = {0};
    for (int i = 0; i < 32; i++) snprintf(actual + i * 2, 3, "%02x", hash[i]);
    return strcmp(actual, expected_hex) == 0 ? 0 : -1;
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
    "Find Seedsow saves", "Download GitLab archive", "Fetch Artemis files",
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

    /* Step 1: load lua modules — try cache first, download if not cached */
    char commit_sha[64] = {0};
    int from_cache = 0;

    /* Read last known commit SHA from SD card */
    {
        char last_sha[64] = {0};
        FILE *lc = fopen("sdmc:/switch/Seedsow-Save-Updater/last_commit.txt", "r");
        if (lc) {
            if (fgets(last_sha, sizeof(last_sha), lc)) {
                /* strip trailing newline */
                size_t l = strlen(last_sha);
                if (l && last_sha[l-1] == '\n') last_sha[--l] = '\0';
            }
            fclose(lc);
        }
        if (cache_valid_commit(last_sha)) {
            LOG("cache: trying commit %s\n", last_sha);
            if (cache_load(last_sha, lua_modules, downloaded_modules, &module_count) == 0) {
                snprintf(commit_sha, sizeof(commit_sha), "%s", last_sha);
                from_cache = 1;
                char cache_msg[80];
                snprintf(cache_msg, sizeof(cache_msg), "%d Lua files from cache (%.12s)", module_count, commit_sha);
                gui_step(GUI_STEP_COMMIT, GUI_DONE, cache_msg);
                LOG("cache hit: %d lua files, commit=%s\n", module_count, commit_sha);
            }
        }
    }

    if (!from_cache) {
        gui_step(GUI_STEP_COMMIT, GUI_ACTIVE, "Downloading GitLab archive\xe2\x80\xa6");
        u8 *zip_buf = (u8 *)malloc(MAX_ZIP);
        if (!zip_buf) {
            gui_step(GUI_STEP_COMMIT, GUI_FAILED, "Out of memory (need 32 MB)");
            gui_result(0, "Memory error", NULL);
            return;
        }
        Buf zb = {zip_buf, 0, MAX_ZIP};
        if (fetch(GITLAB_ARCHIVE, &zb) != 0 || zb.len < 4) {
            free(zip_buf);
            if (gui_cancelled()) return;
            gui_step(GUI_STEP_COMMIT, GUI_FAILED, "Could not download GitLab archive. Check internet connection.");
            gui_result(0, "Download failed", download_error[0] ? download_error : "Server returned an empty archive");
            return;
        }

        if (zip_extract_lua(zip_buf, zb.len, commit_sha) != 0) {
            free(zip_buf);
            clear_downloads();
            if (gui_cancelled()) return;
            gui_step(GUI_STEP_COMMIT, GUI_FAILED, "No Lua modules found in archive");
            gui_result(0, "Archive error", "Could not find any lua/*.lua files in the downloaded archive.");
            return;
        }
        free(zip_buf);

        /* Store to cache and record last commit */
        if (cache_valid_commit(commit_sha)) {
            if (cache_store(commit_sha, lua_modules, downloaded_modules, module_count) == 0) {
                cache_prune(commit_sha);
                /* Write last_commit.txt (cache_store already created the directory) */
                FILE *lc = fopen("sdmc:/switch/Seedsow-Save-Updater/last_commit.txt", "w");
                if (lc) { fputs(commit_sha, lc); fclose(lc); }
                LOG("cache: stored %d files for commit %s\n", module_count, commit_sha);
            }
        }

        char arch_msg[80];
        snprintf(arch_msg, sizeof(arch_msg), "%d Lua files (%.12s)", module_count, commit_sha[0] ? commit_sha : "unknown");
        gui_step(GUI_STEP_COMMIT, GUI_DONE, arch_msg);
        LOG("zip extracted: %d lua files, commit prefix='%s'\n", module_count, commit_sha);
    }

    /* Step 2: fetch Artemis common/ files (core.lua + others) to save:/ root */
    gui_step(GUI_STEP_DOWNLOAD, GUI_ACTIVE, "Fetching Artemis files\xe2\x80\xa6");
    {
        int artemis_ok = 1;
        char fail_name[64] = {0};
        for (int fi = 0; common_filenames[fi] && fi < MAX_COMMON_FILES; fi++) {
            char url[512];
            snprintf(url, sizeof(url), "%s%s", ARTEMIS_COMMON_BASE, common_filenames[fi]);
            u8 *fbuf = (u8 *)malloc(MAX_FILE);
            if (!fbuf) {
                snprintf(fail_name, sizeof(fail_name), "%s", common_filenames[fi]);
                artemis_ok = 0; break;
            }
            Buf fb = {fbuf, 0, MAX_FILE};
            if (fetch(url, &fb) != 0 || fb.len == 0) {
                free(fbuf);
                if (gui_cancelled()) { clear_downloads(); return; }
                snprintf(fail_name, sizeof(fail_name), "%s", common_filenames[fi]);
                artemis_ok = 0; break;
            }
            /* Compact the allocation */
            u8 *compact = realloc(fb.buf, fb.len ? fb.len : 1);
            if (compact) { fb.buf = compact; fb.cap = fb.len; }
            downloaded_common[fi].buf = fb.buf;
            downloaded_common[fi].len = fb.len;
            downloaded_common[fi].cap = fb.cap;
            common_count = fi + 1;
            LOG("artemis common: fetched %s (%zu bytes)\n", common_filenames[fi], fb.len);
        }
        /* Also fetch seedsow_save/ files (e.g. core.lua) into the same array */
        for (int fi = 0; artemis_ok && save_filenames[fi] && common_count < MAX_COMMON_FILES; fi++) {
            char url[512];
            snprintf(url, sizeof(url), "%s%s", ARTEMIS_SAVE_BASE, save_filenames[fi]);
            u8 *fbuf = (u8 *)malloc(MAX_FILE);
            if (!fbuf) {
                snprintf(fail_name, sizeof(fail_name), "%s", save_filenames[fi]);
                artemis_ok = 0; break;
            }
            Buf fb = {fbuf, 0, MAX_FILE};
            if (fetch(url, &fb) != 0 || fb.len == 0) {
                free(fbuf);
                if (gui_cancelled()) { clear_downloads(); return; }
                snprintf(fail_name, sizeof(fail_name), "%s", save_filenames[fi]);
                artemis_ok = 0; break;
            }
            u8 *compact = realloc(fb.buf, fb.len ? fb.len : 1);
            if (compact) { fb.buf = compact; fb.cap = fb.len; }
            downloaded_common[common_count].buf = fb.buf;
            downloaded_common[common_count].len = fb.len;
            downloaded_common[common_count].cap = fb.cap;
            /* Point common_filenames slot to the save_filenames entry */
            common_filenames[common_count] = save_filenames[fi];
            common_count++;
            LOG("artemis save: fetched %s (%zu bytes)\n", save_filenames[fi], fb.len);
        }
        if (!artemis_ok) {
            clear_downloads();
            gui_step(GUI_STEP_DOWNLOAD, GUI_FAILED, "Could not fetch Artemis files");
            char errmsg[320];
            snprintf(errmsg, sizeof(errmsg), "Failed on %s: %s\nNothing was written to the save.", fail_name,
                     download_error[0] ? download_error : "Server returned an empty file");
            gui_result(0, "Download failed", errmsg);
            return;
        }
    }
    char artemis_msg[64];
    snprintf(artemis_msg, sizeof(artemis_msg), "%d Artemis files", common_count);
    gui_step(GUI_STEP_DOWNLOAD, GUI_DONE, artemis_msg);
    LOG("artemis: %d files fetched total\n", common_count);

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
    json_asset_url((char *)json_buf, asset_url, sizeof(asset_url));
    json_digest((char *)json_buf, digest_hex);
    LOG("kaihen: json bytes=%zu tag='%s' asset_url='%s'\n", jb.len, tag, asset_url);
    free(json_buf);

    if (!asset_url[0]) {
        gui_step(GUI_STEP_COMMIT, GUI_FAILED, "No release asset found");
        gui_result(0, "Release error", "Could not find a downloadable asset in the latest kaiHEN release.");
        return;
    }
    char tag_msg[80];
    snprintf(tag_msg, sizeof(tag_msg), "Release %s", tag);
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
