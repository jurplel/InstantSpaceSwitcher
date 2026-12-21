#include "../ISS/include/ISS.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <string.h>

static void print_usage(const char *progName) {
    fprintf(stderr, "Usage: %s [left|right|index <n>|appspace <pid>]\n", progName);
}

// Resolve which space a process's windows live on. Read-only: needs no event
// tap, so it runs before iss_init and works from a one-shot process (unlike
// switching, which the Dock ignores when posted from short-lived processes).
static int run_appspace(const char *pidArg) {
    char *endPtr = NULL;
    long parsed = strtol(pidArg, &endPtr, 10);
    if (endPtr == pidArg || parsed <= 0) {
        fprintf(stderr, "pid must be a positive integer.\n");
        return 1;
    }

    ISSSpaceInfo info;
    if (!iss_get_space_info(&info)) {
        fprintf(stderr, "Failed to read space info.\n");
        return 1;
    }

    unsigned int index = 0;
    if (!iss_get_space_index_for_app((pid_t)parsed, &info, &index)) {
        fprintf(stderr, "No windows on any known space for pid %ld.\n", parsed);
        return 1;
    }

    printf("%u\n", index + 1); // one-based, matching the `index` command
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 2 && (!strcmp(argv[1], "appspace") || !strcmp(argv[1], "a"))) {
        return run_appspace(argv[2]);
    }
    if (argc > 1 && !strcmp(argv[1], "appspace")) {
        print_usage(argv[0]);
        return 1;
    }

    if (!iss_init()) {
        fprintf(stderr, "Failed to initialize ISS (event tap). Check accessibility and input monitoring permissions.\n");
        return 1;
    }

    ISSDirection direction = ISSDirectionLeft;
    bool useIndex = false;
    unsigned int targetIndex = 0;

    if (argc > 1) {
        if (!strcmp(argv[1], "right") || !strcmp(argv[1], "r") || !strcmp(argv[1], "1")) {
            direction = ISSDirectionRight;
        } else if (!strcmp(argv[1], "left") || !strcmp(argv[1], "l") || !strcmp(argv[1], "0")) {
            direction = ISSDirectionLeft;
        } else if (!strcmp(argv[1], "index") || !strcmp(argv[1], "i")) {
            if (argc < 3) {
                print_usage(argv[0]);
                iss_destroy();
                return 1;
            }
            char *endPtr = NULL;
            long parsed = strtol(argv[2], &endPtr, 10);
            if (endPtr == argv[2] || parsed < 1) {
                fprintf(stderr, "Index must be a positive integer.\n");
                iss_destroy();
                return 1;
            }
            useIndex = true;
            targetIndex = (unsigned int)(parsed - 1); // convert to zero-based
        } else {
            print_usage(argv[0]);
            iss_destroy();
            return 1;
        }
    }

    bool success = false;
    if (useIndex) {
        success = iss_switch_to_index(targetIndex);
    } else {
        success = iss_switch(direction);
    }

    if (!success) {
        fprintf(stderr, "Switch request failed. Check space bounds or permissions.\n");
        iss_destroy();
        return 1;
    }

    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.3, false);
    iss_destroy();
    return 0;
}
