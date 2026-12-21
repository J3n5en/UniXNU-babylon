// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal Developer-ID-signed exec trampoline for UniXNU LaunchDaemons/LaunchAgents
// so macOS Background Task Management (BTM) consolidates them cleanly under
// org.unixnu.BabylonTouchControl ("MIX Fold 3 控制中心") instead of "sh" / "Unknown Developer".
// Not setuid; strictly allowlists /bin/sh and /private/var/ngpu/ targets.

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int is_allowed_target(const char *path) {
    if (!path) return 0;
    if (strcmp(path, "/bin/sh") == 0) return 1;
    if (strncmp(path, "/private/var/ngpu/", 18) == 0) return 1;
    return 0;
}

int main(int argc, char *argv[]) {
    if (argc < 2 || !is_allowed_target(argv[1])) {
        fprintf(stderr, "babylon-exec: disallowed target\n");
        return 126;
    }
    execv(argv[1], &argv[1]);
    perror("babylon-exec: execv");
    return 127;
}
