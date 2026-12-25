/* psx_launcher_data.h -- the data folder RecompLauncher gives a game.
 *
 * RecompLauncher starts a game (and its setup step) with RECOMPLAUNCHER_DATA
 * set to the game's own data folder, {install}/recompdata. Under it the game
 * reads and writes only in its install folder and that folder: what it writes
 * anywhere else is left behind when the launcher moves, backs up or removes
 * the game. Caches, anything that can be made again, go in its cache/
 * subfolder, which backups and cloud saves leave out.
 *
 *   RECOMPLAUNCHER_DATA set   -> shared BIOS folder: <data>/bios
 *                                the player's discs: <data>/game.user.toml,
 *                                  layered over the shipped game.toml
 *                                toolchain pack, mod caches: <data>/cache/...
 *                                settings, sidecars and memory cards stay in
 *                                the game folder, as without the launcher;
 *                                a bare file name is taken beside the program,
 *                                not from the working folder
 *   not set                   -> every place as before
 *
 * RECOMPLAUNCHER=1 is set for every game the launcher starts. The launcher
 * installs each release itself, so nothing then checks for updates.
 *
 * https://github.com/elripalda/RecompLauncher/blob/main/docs/DEVELOPERS.md
 * ("Where your game writes").
 */
#ifndef PSX_LAUNCHER_DATA_H
#define PSX_LAUNCHER_DATA_H

#include <stdio.h>
#include <stdlib.h>

#if defined(_WIN32)
#define PSX_LAUNCHER_DATA_SEP "\\"
#else
#define PSX_LAUNCHER_DATA_SEP "/"
#endif

/* The launcher's data folder, or NULL when the game was not started by it. */
static inline const char* psx_launcher_data(void) {
    const char* d = getenv("RECOMPLAUNCHER_DATA");
    return (d && d[0]) ? d : NULL;
}

/* True when RecompLauncher started this program (RECOMPLAUNCHER=1). */
static inline int psx_launcher_started(void) {
    const char* v = getenv("RECOMPLAUNCHER");
    return v && v[0] && v[0] != '0';
}

/* <data>/<sub> (sub may be empty for the folder itself). Returns 1 when
 * RECOMPLAUNCHER_DATA is set and the path fits, 0 otherwise (out is then "").
 * The folder need not exist yet. */
static inline int psx_launcher_data_path(char* out, size_t cap, const char* sub) {
    const char* d = psx_launcher_data();
    int n;
    if (!out || cap == 0)
        return 0;
    out[0] = '\0';
    if (!d)
        return 0;
    if (sub && sub[0])
        n = snprintf(out, cap, "%s" PSX_LAUNCHER_DATA_SEP "%s", d, sub);
    else
        n = snprintf(out, cap, "%s", d);
    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return 0;
    }
#if defined(_WIN32)
    for (char* c = out; *c; ++c)
        if (*c == '/')
            *c = '\\';
#endif
    return 1;
}

#endif /* PSX_LAUNCHER_DATA_H */
