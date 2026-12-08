/* update.c - OTA update via GitHub Releases, using the system curl
 * (preinstalled on Raspberry Pi OS and Windows 10+). All network work
 * happens in worker threads with bounded curl timeouts, so the UI
 * never blocks. The previous binary is kept beside the new one as
 * .bak for manual rollback. */
#include "update.h"
#include "cardfw.h"
#include "config.h"
#include "events.h"
#include "version.h"
#include "crypto.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#ifdef _WIN32
#include <windows.h>
#define popen_c  _popen
#define pclose_c _pclose
#define UPD_ASSET "recorder_ui.exe"
#else
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#define popen_c  popen
#define pclose_c pclose
#define UPD_ASSET "recorder_ui"
#endif

static volatile upd_state_t st = UPD_IDLE;
static char msg[200] = "";
static char latest_tag[40];     /* raw tag of the newest release   */
static char asset_url[240];     /* API url of the matching asset -
                                 * works for private repos too     */

upd_state_t update_state(void)   { return st; }
const char *update_message(void) { return msg; }

static void set_msg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
}

/* run a command, capture stdout (bounded) */
static int run_capture(const char *cmd, char *out, int n)
{
    FILE *p = popen_c(cmd, "r");
    if (!p) return -1;
    int got = (int)fread(out, 1, (size_t)(n - 1), p);
    out[got < 0 ? 0 : got] = 0;
    pclose_c(p);
    return got > 0 ? 0 : -1;
}

/* "v1.2.3" / "1.2.3" -> comparable number; -1 if unparseable */
static long ver_num(const char *s)
{
    if (*s == 'v' || *s == 'V') s++;
    int a = 0, b = 0, c = 0;
    if (sscanf(s, "%d.%d.%d", &a, &b, &c) < 2) return -1;
    return (long)a * 1000000L + b * 1000L + c;
}

/* ---- input hardening for shell command construction ----------------
 * update_repo comes from recorder.ini and latest_tag / asset_url come
 * straight out of the GitHub JSON response; all three end up on a curl
 * command line handed to system()/popen(), so each is validated before
 * use to stop shell-metacharacter injection. */

/* strict version tag: optional v/V then 1-4 dot-separated decimal
 * groups, e.g. "v1.2.3" (matches ^v?[0-9]+(\.[0-9]+){0,3}$) */
static int valid_tag(const char *s)
{
    if (!s || !*s) return 0;
    if (*s == 'v' || *s == 'V') s++;
    int groups = 1, digits = 0;
    for (; *s; s++) {
        if (*s >= '0' && *s <= '9') { digits++; continue; }
        if (*s == '.') {
            if (digits == 0 || ++groups > 4) return 0;
            digits = 0;
            continue;
        }
        return 0;
    }
    return digits > 0;
}

/* owner/repo: letters, digits, - _ . and exactly one '/' separator */
static int valid_repo(const char *s)
{
    if (!s || !*s) return 0;
    int slashes = 0;
    for (; *s; s++) {
        char c = *s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
            continue;
        if (c == '/') { if (++slashes > 1) return 0; continue; }
        return 0;
    }
    return slashes == 1;
}

/* asset_url is double-quoted in the command; reject controls, spaces and
 * the metacharacters that could break out of the quotes or the shell */
static int url_safe(const char *s)
{
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7f) return 0;
        if (strchr("\"'`$\\ ;|&<>(){}*?", c)) return 0;
    }
    return 1;
}

/* a GitHub token is letters, digits and '_' only; anything else is not a
 * token and must never reach the shell command line */
static int token_ok(const char *t)
{
    if (!*t) return 0;
    for (; *t; t++) {
        char c = *t;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }
    return 1;
}

static void auth_arg(char *buf, int n)
{
    if (token_ok(g_cfg.update_token))
        snprintf(buf, (size_t)n, "-H \"Authorization: Bearer %s\" ",
                 g_cfg.update_token);
    else
        buf[0] = 0;
}

/* find the API url of the asset named UPD_ASSET in the release JSON
 * (each asset object carries "url":".../releases/assets/ID" followed
 * by its "name") - downloading via that url with Accept:
 * application/octet-stream works for public AND private repos */
static const char *json_str(const char *p, const char *key, char *out, int n);

/* SHA-256 GitHub publishes for the release asset ("digest": "sha256:..."),
 * empty when the release does not carry one (older releases) */
static char asset_digest[65];
static void find_asset_digest(const char *body)
{
    asset_digest[0] = 0;
    const char *p = body;
    char nm[64];
    while ((p = json_str(p, "name", nm, sizeof(nm))) != NULL) {
        if (strcmp(nm, UPD_ASSET)) continue;
        /* the digest belongs to this asset only if it comes before the
         * asset's last field (browser_download_url) */
        const char *end = strstr(p, "browser_download_url");
        char dg[80];
        const char *q = json_str(p, "digest", dg, sizeof(dg));
        if (q && (!end || q < end) && !strncmp(dg, "sha256:", 7) &&
            strlen(dg) == 71)
            memcpy(asset_digest, dg + 7, 65);
        return;
    }
}

/* SHA-256 of a whole file as 64 hex chars; -1 = cannot read */
static int file_sha256_hex(const char *path, char hex[65])
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return -1; }
    unsigned char *buf = malloc((size_t)n);
    if (!buf) { fclose(f); return -1; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) { free(buf); return -1; }
    unsigned char d[32];
    sha256(buf, (size_t)n, d);
    free(buf);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
    return 0;
}

static void find_asset_url(const char *body)
{
    asset_url[0] = 0;
    const char *p = body;
    while ((p = strstr(p, "\"url\":\"")) != NULL) {
        p += 7;
        const char *e = strchr(p, '\"');
        if (!e) return;
        const char *marker = strstr(p, "/releases/assets/");
        if (marker && marker < e) {
            const char *nm = strstr(e, "\"name\":\"");
            if (nm) {
                nm += 8;
                size_t al = strlen(UPD_ASSET);
                if (!strncmp(nm, UPD_ASSET, al) && nm[al] == '\"') {
                    size_t len = (size_t)(e - p);
                    if (len >= sizeof(asset_url))
                        len = sizeof(asset_url) - 1;
                    memcpy(asset_url, p, len);
                    asset_url[len] = 0;
                    return;
                }
            }
        }
        p = e;
    }
}

/* ---- any release asset by file extension (card firmware) ---------------
 * The GitHub API answers in formatted JSON ("key": "value" with spaces and
 * line breaks), so the values are read with a small tolerant reader. */

/* value of the first string member `key` at or after p; NULL if none.
 * The value is copied without its quotes; escapes are not expected in the
 * fields read here (urls, file names, tags). */
static const char *json_str(const char *p, const char *key, char *out, int n)
{
    char pat[40];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    size_t pl = strlen(pat);
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + pl;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q != ':') { p += pl; continue; }
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q != '\"') { p += pl; continue; }
        q++;
        int i = 0;
        while (*q && *q != '\"' && i < n - 1) out[i++] = *q++;
        out[i] = 0;
        return q;
    }
    return NULL;
}

static int ends_with_nocase(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    if (a < b) return 0;
    s += a - b;
    for (; *suffix; s++, suffix++) {
        char x = *s, y = *suffix;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return 1;
}

int update_fetch_asset(const char *repo, const char *suffix,
                       const char *outfile, char *name, int name_n,
                       char *tag, int tag_n, char *err, int err_n)
{
    static char body[262144];           /* the 10 newest releases */
    static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    char auth[120], cmd[620], url[260], nm[100];
    int rc = -1;

    if (name_n > 0) name[0] = 0;
    if (tag_n > 0)  tag[0] = 0;
    if (!valid_repo(repo)) {
        snprintf(err, (size_t)err_n, "Repository '%s' has invalid characters",
                 repo);
        return -1;
    }
    pthread_mutex_lock(&mtx);
    auth_arg(auth, sizeof(auth));
    snprintf(cmd, sizeof(cmd),
             "curl -sL -m 20 %s"
             "\"https://api.github.com/repos/%s/releases?per_page=10\"",
             auth, repo);
    if (run_capture(cmd, body, sizeof(body)) != 0) {
        snprintf(err, (size_t)err_n,
                 "Update server not reachable - check the network");
        goto out;
    }

    /* every asset object starts with its API url (.../releases/assets/ID)
     * followed by its name; releases come newest first, so the first file
     * with the wanted extension is the newest one */
    url[0] = 0;
    const char *p = body, *hit = NULL;
    while ((p = strstr(p, "/releases/assets/")) != NULL) {
        const char *b = p;
        while (b > body && b[-1] != '\"') b--;          /* start of the url */
        const char *e = strchr(p, '\"');
        if (!e) break;
        if (json_str(e, "name", nm, sizeof(nm)) &&
            ends_with_nocase(nm, suffix) &&
            (size_t)(e - b) < sizeof(url) && !strncmp(b, "https://", 8)) {
            memcpy(url, b, (size_t)(e - b));
            url[e - b] = 0;
            hit = b;
            break;
        }
        p = e;
    }
    if (!hit) {
        if (strstr(body, "\"tag_name\""))
            snprintf(err, (size_t)err_n,
                     "No %s file in the releases of %s", suffix, repo);
        else
            snprintf(err, (size_t)err_n, "No release found on %s", repo);
        goto out;
    }
    if (!url_safe(url)) {
        snprintf(err, (size_t)err_n, "Download address refused (unsafe)");
        goto out;
    }
    /* the release this asset belongs to: the last tag before it */
    {
        const char *t = body, *last = NULL;
        char tg[40];
        while ((t = strstr(t, "\"tag_name\"")) != NULL && t < hit) {
            last = t;
            t += 10;
        }
        if (last && json_str(last, "tag_name", tg, sizeof(tg)) && tag_n > 0)
            snprintf(tag, (size_t)tag_n, "%s", tg);
    }
    /* file name for the screen: plain characters only */
    {
        int i = 0;
        for (const char *c = nm; *c && i < name_n - 1; c++)
            if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                (*c >= '0' && *c <= '9') || *c == '.' || *c == '_' ||
                *c == '-')
                name[i++] = *c;
        if (name_n > 0) name[i] = 0;
    }

    remove(outfile);
    snprintf(cmd, sizeof(cmd),
             "curl -sL -m 120 %s-H \"Accept: application/octet-stream\""
             " -o %s \"%s\"", auth, outfile, url);
    if (system(cmd) != 0) {
        remove(outfile);
        snprintf(err, (size_t)err_n, "Download failed - try again");
        goto out;
    }
    rc = 0;
out:
    pthread_mutex_unlock(&mtx);
    return rc;
}

/* file name made of letters, digits and . _ - only (goes into a URL) */
static int plain_name(const char *s)
{
    if (!*s || *s == '.') return 0;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
              (*s >= '0' && *s <= '9') || *s == '.' || *s == '_' ||
              *s == '-'))
            return 0;
    return 1;
}

int update_fetch_repo_file(const char *repo, const char *dir,
                           const char *suffix, const char *outfile,
                           char *name, int name_n, char *err, int err_n)
{
    static char body[65536];            /* listing of one small folder */
    static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    char auth[120], cmd[620], nm[100], best[100] = "";
    int rc = -1;

    if (name_n > 0) name[0] = 0;
    if (!valid_repo(repo) || !plain_name(dir)) {
        snprintf(err, (size_t)err_n, "Repository '%s' has invalid characters",
                 repo);
        return -1;
    }
    pthread_mutex_lock(&mtx);
    auth_arg(auth, sizeof(auth));
    snprintf(cmd, sizeof(cmd),
             "curl -sL -m 20 %s"
             "\"https://api.github.com/repos/%s/contents/%s\"",
             auth, repo, dir);
    if (run_capture(cmd, body, sizeof(body)) != 0) {
        snprintf(err, (size_t)err_n,
                 "Update server not reachable - check the network");
        goto out;
    }
    /* a folder listing is an array of objects, each with a "name"; the
     * listing is in name order, so the last match is the highest name */
    {
        const char *p = body;
        while ((p = json_str(p, "name", nm, sizeof(nm))) != NULL)
            if (ends_with_nocase(nm, suffix) && plain_name(nm))
                snprintf(best, sizeof(best), "%s", nm);
    }
    if (!best[0]) {
        snprintf(err, (size_t)err_n, "No %s file in the folder %s of %s",
                 suffix, dir, repo);
        rc = 1;
        goto out;
    }
    remove(outfile);
    snprintf(cmd, sizeof(cmd),
             "curl -sL -m 120 %s-H \"Accept: application/vnd.github.raw\""
             " -o %s \"https://api.github.com/repos/%s/contents/%s/%s\"",
             auth, outfile, repo, dir, best);
    if (system(cmd) != 0) {
        remove(outfile);
        snprintf(err, (size_t)err_n, "Download failed - try again");
        goto out;
    }
    if (name_n > 0) snprintf(name, (size_t)name_n, "%s", best);
    rc = 0;
out:
    pthread_mutex_unlock(&mtx);
    return rc;
}

static void *check_thread(void *a)
{
    (void)a;
    char auth[120], cmd[360];
    static char body[32768];

    if (!valid_repo(g_cfg.update_repo)) {
        set_msg("Update repo '%s' has invalid characters", g_cfg.update_repo);
        st = UPD_ERROR;
        return NULL;
    }

    auth_arg(auth, sizeof(auth));
    snprintf(cmd, sizeof(cmd),
             "curl -sL -m 15 %s"
             "https://api.github.com/repos/%s/releases/latest",
             auth, g_cfg.update_repo);

    if (run_capture(cmd, body, sizeof(body)) != 0) {
        set_msg("Update server not reachable - check the network");
        st = UPD_ERROR;
        return NULL;
    }

    char *t = strstr(body, "\"tag_name\"");
    if (!t || !(t = strchr(t, ':')) || !(t = strchr(t, '\"'))) {
        set_msg("No release found on %s", g_cfg.update_repo);
        st = UPD_ERROR;
        return NULL;
    }
    t++;
    int i = 0;
    while (t[i] && t[i] != '\"' && i < (int)sizeof(latest_tag) - 1) {
        latest_tag[i] = t[i];
        i++;
    }
    latest_tag[i] = 0;

    /* the tag is used to build a download URL later; reject anything
     * that isn't a plain version so it can't smuggle shell text */
    if (!valid_tag(latest_tag)) {
        set_msg("Release tag '%s' is not a valid version", latest_tag);
        st = UPD_ERROR;
        return NULL;
    }

    find_asset_url(body);
    find_asset_digest(body);

    long remote = ver_num(latest_tag), local = ver_num(FW_VERSION);
    if (remote < 0) {
        set_msg("Release tag '%s' is not a version", latest_tag);
        st = UPD_ERROR;
    } else if (remote > local) {
        set_msg("Version %s is available (installed: %s)",
                latest_tag, FW_VERSION);
        st = UPD_NEWER;
        event_log("SYSTEM", "Software update available: %s", latest_tag);
    } else {
        set_msg("Up to date - version %s is the newest", FW_VERSION);
        st = UPD_UPTODATE;
    }
    return NULL;
}

static void *apply_thread(void *a)
{
    (void)a;
    char auth[120], cmd[500], self[512];

    /* re-validate every externally-sourced field that feeds system():
     * repo/tag were checked in check_thread, asset_url comes from the
     * release JSON and is checked here before it hits the shell */
    if (!valid_repo(g_cfg.update_repo) || !valid_tag(latest_tag) ||
        (asset_url[0] && !url_safe(asset_url))) {
        set_msg("Update aborted - unsafe repo/tag/asset value");
        st = UPD_ERROR;
        return NULL;
    }

    auth_arg(auth, sizeof(auth));
    if (asset_url[0])
        /* API asset endpoint: valid for public and private repos */
        snprintf(cmd, sizeof(cmd),
                 "curl -sL -m 300 %s-H \"Accept: application/"
                 "octet-stream\" -o recorder_ui.update \"%s\"",
                 auth, asset_url);
    else
        snprintf(cmd, sizeof(cmd),
                 "curl -sL -m 300 %s-o recorder_ui.update "
                 "\"https://github.com/%s/releases/download/%s/%s\"",
                 auth, g_cfg.update_repo, latest_tag, UPD_ASSET);

    set_msg("Downloading %s ...", latest_tag);
    if (system(cmd) != 0) {
        set_msg("Download failed - try again");
        st = UPD_ERROR;
        return NULL;
    }

    /* sanity: a real binary, not a 404 page */
    FILE *f = fopen("recorder_ui.update", "rb");
    long sz = 0;
    if (f) { fseek(f, 0, SEEK_END); sz = ftell(f); fclose(f); }
    if (sz < 200000) {
        remove("recorder_ui.update");
        set_msg("Download invalid (asset %s missing on release %s?)",
                UPD_ASSET, latest_tag);
        st = UPD_ERROR;
        return NULL;
    }

    /* integrity: the file must be exactly what the release published */
    int hash_checked = 0;
    if (asset_digest[0]) {
        char hx[65];
        if (file_sha256_hex("recorder_ui.update", hx) != 0 ||
            strcmp(hx, asset_digest)) {
            remove("recorder_ui.update");
            set_msg("Download corrupt (check sum does not match) - try again");
            st = UPD_ERROR;
            return NULL;
        }
        hash_checked = 1;
    }

    /* swap: running binary -> .bak, update -> binary */
#ifdef _WIN32
    if (!GetModuleFileNameA(NULL, self, sizeof(self))) {
        set_msg("Install failed (own path unknown)");
        st = UPD_ERROR;
        return NULL;
    }
    remove("recorder_ui.bak");
    if (!MoveFileExA(self, "recorder_ui.bak",
                     MOVEFILE_REPLACE_EXISTING) ||
        !MoveFileExA("recorder_ui.update", self, 0)) {
        set_msg("Install failed while swapping files");
        st = UPD_ERROR;
        return NULL;
    }
#else
    ssize_t sl = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (sl <= 0) {
        set_msg("Install failed (own path unknown)");
        st = UPD_ERROR;
        return NULL;
    }
    self[sl] = 0;

    /* it must be a program for THIS machine: same executable format,
     * word size, byte order and processor as the running one */
    {
        unsigned char a[20], b[20];
        FILE *fa = fopen("recorder_ui.update", "rb");
        FILE *fb = fopen(self, "rb");
        int ok = fa && fb && fread(a, 1, 20, fa) == 20 && fread(b, 1, 20, fb) == 20 &&
                 !memcmp(a, "\x7f" "ELF", 4) && a[4] == b[4] && a[5] == b[5] &&
                 a[18] == b[18] && a[19] == b[19];
        if (fa) fclose(fa);
        if (fb) fclose(fb);
        if (!ok) {
            remove("recorder_ui.update");
            set_msg("Download is not a recorder program for this unit");
            st = UPD_ERROR;
            return NULL;
        }
    }

    /* Swap that survives a power cut at any moment:
     *  1. the new file is executable and on the medium BEFORE it goes live
     *  2. the old program stays reachable as recorder_ui.bak (hard link)
     *  3. one rename replaces the program in a single step - there is never
     *     a moment without a runnable recorder_ui
     *  4. update.pending arms the rollback: scripts/recorder-rollback.sh
     *     (run before every start) puts .bak back if the new program fails
     *     to start three times; the program removes the file once it has
     *     run normally for two minutes (update_note_healthy). */
    int fd = open("recorder_ui.update", O_RDONLY);
    int ok = fd >= 0 && fchmod(fd, 0755) == 0 && fsync(fd) == 0;
    if (fd >= 0) close(fd);
    remove("recorder_ui.bak");
    if (!ok || link(self, "recorder_ui.bak") != 0 ||
        rename("recorder_ui.update", self) != 0) {
        set_msg("Install failed while swapping files");
        st = UPD_ERROR;
        return NULL;
    }
    {
        FILE *pf = fopen("update.pending", "w");
        if (pf) {
            fputs("0\n", pf);
            fflush(pf);
            fsync(fileno(pf));
            fclose(pf);
        }
        int dfd = open(".", O_RDONLY);
        if (dfd >= 0) { fsync(dfd); close(dfd); }
    }
#endif

    event_log("SYSTEM", "Software updated %s -> %s (%s); restarting",
              FW_VERSION, latest_tag,
              hash_checked ? "check sum verified" : "release has no check sum");
    set_msg("Installed %s - restarting", latest_tag);
    st = UPD_RESTARTING;

#ifdef _WIN32
    Sleep(1200);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    if (CreateProcessA(self, NULL, NULL, NULL, FALSE, 0, NULL, NULL,
                       &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    exit(0);
#else
    sleep(1);
    exit(0);   /* systemd Restart=always relaunches the new binary */
#endif
    return NULL;
}

/* called with every healthy watchdog beat (every 10 s): after two minutes of
 * normal running the new program is accepted and the rollback disarmed */
void update_note_healthy(void)
{
    static int beats, done;
    if (done || ++beats < 12) return;
    done = 1;
    FILE *f = fopen("update.pending", "r");
    if (!f) return;
    fclose(f);
    remove("update.pending");
    event_log("SYSTEM", "Software %s runs normally after the update "
              "(previous version kept as recorder_ui.bak)", FW_VERSION);
}

/* at start: report a rollback done by scripts/recorder-rollback.sh */
void update_boot_note(void)
{
    FILE *f = fopen("update.rolledback", "r");
    if (!f) return;
    char why[80] = "";
    if (fgets(why, sizeof(why), f)) why[strcspn(why, "\r\n")] = 0;
    fclose(f);
    remove("update.rolledback");
    event_log("SYSTEM", "Software update ROLLED BACK to %s: the new version "
              "did not start (%s)", FW_VERSION, why);
}

void update_check_async(void)
{
    if (st == UPD_CHECKING || st == UPD_DOWNLOADING) return;
    if (!g_cfg.update_repo[0]) {
        set_msg("Update server not configured (recorder.ini"
                " [update] update_repo)");
        st = UPD_ERROR;
        return;
    }
    st = UPD_CHECKING;
    set_msg("Contacting the update server ...");
    pthread_t t;
    pthread_create(&t, NULL, check_thread, NULL);
}

void update_apply_async(void)
{
    if (st != UPD_NEWER) return;
    /* the restart at the end would cut a card update in half */
    if (cardfw_state() == CF_INSTALLING) return;
    st = UPD_DOWNLOADING;
    pthread_t t;
    pthread_create(&t, NULL, apply_thread, NULL);
}
