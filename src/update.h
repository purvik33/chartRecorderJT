/* update.h - over-the-air software update from GitHub Releases.
 *
 * Server = a GitHub repository (recorder.ini [update] update_repo,
 * e.g. "jetpace/pr40-firmware"; update_token for private repos).
 * Each release is a tag "vX.Y.Z" carrying one binary asset per
 * platform: "recorder_ui" (Pi) / "recorder_ui.exe" (Windows sim).
 *
 * Flow: check (GitHub API, version compare) -> download the asset ->
 * sanity check -> swap binaries keeping the old one as .bak ->
 * restart. Both steps run in worker threads; the UI polls
 * update_state()/update_message(). */
#ifndef UPDATE_H
#define UPDATE_H

typedef enum {
    UPD_IDLE = 0,
    UPD_CHECKING,      /* talking to the update server   */
    UPD_UPTODATE,      /* no newer release               */
    UPD_NEWER,         /* newer release found            */
    UPD_DOWNLOADING,   /* fetching + installing          */
    UPD_RESTARTING,    /* installed, about to restart    */
    UPD_ERROR
} upd_state_t;

upd_state_t update_state(void);
const char *update_message(void);   /* human-readable status line */

void update_check_async(void);      /* -> UPTODATE / NEWER / ERROR */
void update_apply_async(void);      /* only valid in UPD_NEWER     */

/* Download the newest release asset whose file name ends in `suffix`
 * (e.g. ".jfw") from the GitHub repository `repo` into `outfile` (a plain
 * file name in the working directory). Blocking: call it from a worker
 * thread. Returns 0, or -1 with a text for the operator in err. name / tag
 * receive the asset's file name and the release tag it came from. */
int update_fetch_asset(const char *repo, const char *suffix,
                       const char *outfile, char *name, int name_n,
                       char *tag, int tag_n, char *err, int err_n);

/* Download a file whose name ends in `suffix` from the folder `dir` of the
 * repository's default branch (a file that was simply pushed / uploaded to
 * the repository). With several such files the last one in name order is
 * taken. Returns 0, 1 when the folder holds no such file, -1 on an error;
 * err has a text for the operator in both non-zero cases. Blocking. */
int update_fetch_repo_file(const char *repo, const char *dir,
                           const char *suffix, const char *outfile,
                           char *name, int name_n, char *err, int err_n);

/* rollback support (see apply_thread): */
void update_note_healthy(void);   /* every healthy watchdog beat */
void update_boot_note(void);      /* once at start, after the event log is up */

#endif
