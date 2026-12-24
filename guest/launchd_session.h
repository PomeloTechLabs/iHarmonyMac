// SPDX-License-Identifier: GPL-3.0-or-later
// Trial only. Sample the console on the existing host bridge heartbeat.
// Do not add a daemon, block configd, change login, or restart the shell.
#pragma once
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "desktop_processes.h"
#include "launchd_session_state.h"

static bool desktop_console(void) {
    struct stat st;
    return !stat("/dev/console", &st) && st.st_uid == 501;
}

static void observe_console(void) {
    static MineSessionState state;
    static pid_t child, helper;
    if (child > 0) {
        int status;
        const pid_t done = waitpid(child, &status, WNOHANG);
        if (done == child || (done < 0 && errno == ECHILD)) child = 0;
    }
    // Fast path for the entire interactive session. After a logout or a
    // WindowServer restart the old helper dies and the GUI domain changes.
    if (child > 0 || (helper > 1 && !kill(helper, 0)) || !desktop_console()) return;
    MineAquaPids ids;
    MineDesktopProcesses snapshot = mine_desktop_snapshot(501, &ids);
    helper = ids.backdrop;
    if (!snapshot.complete || !desktop_console() ||
        !mine_session_request(&state, ids.finder, ids.dock, helper)) return;
    char *argv[] = {"/bin/launchctl", "kickstart", "gui/501/dev.mine.desktop.backdrop", NULL};
    char *env[] = {"PATH=/usr/bin:/bin", NULL};
    pid_t pid;
    if (!posix_spawn(&pid, argv[0], NULL, NULL, argv, env)) child = pid;
}
