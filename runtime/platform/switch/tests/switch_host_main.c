/*
 * ps3recomp - a command-line program of this tree as a Switch homebrew title
 *
 * The toolkit's test and replay programs are written for a terminal: they
 * take arguments, read the environment, print and return a status. A
 * homebrew title has none of that, so this file is the main() of such a
 * program on the Switch (ps3_switch_program, in this folder's parent's
 * CMakeLists.txt, renames the program's own to ps3_switch_program_main):
 *
 *   - the console layer's start (ps3_console_init): the title's folder
 *     sdmc:/switch/<name>/ as the working directory, and stdout and stderr
 *     in <name>.log there;
 *   - <name>.cfg in that folder, when it is there, gives the environment and
 *     the arguments, a line each: KEY=VALUE, or "arg <text>". Without
 *     arguments from the file the one built in is used (PS3_SWITCH_ARG1);
 *   - the status the program returned or passed to exit() is the log's last
 *     line, "[switch] exit <n>" (switch_host.c), which a script waits for.
 *
 * The heap is PS3_SWITCH_HEAP_MB (256): what is left of the process's memory
 * is the guest address space's to commit.
 */
#if defined(__SWITCH__)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <switch.h>

#include "../../host_console.h"

#ifndef PS3_SWITCH_NAME
#define PS3_SWITCH_NAME "program"
#endif
#ifndef PS3_SWITCH_HEAP_MB
#define PS3_SWITCH_HEAP_MB 256
#endif

size_t __nx_heap_size = (size_t)PS3_SWITCH_HEAP_MB << 20;

/* The program's main, by either language's name for it. */
extern int ps3_switch_program_main(int, char**) __attribute__((weak));
extern int _Z23ps3_switch_program_mainiPPc(int, char**) __attribute__((weak));

#define ARG_MAX_N 32
static char* s_argv[ARG_MAX_N + 1];
static int   s_argc;

static void add_arg(const char* a)
{
    if (s_argc < ARG_MAX_N) s_argv[s_argc++] = strdup(a);
}

static int read_config(void)
{
    FILE* f = fopen(PS3_SWITCH_NAME ".cfg", "r");
    if (!f) return 0;
    char line[1024];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' ')) line[--len] = 0;
        if (!len || line[0] == '#') continue;
        if (!strncmp(line, "arg ", 4)) { add_arg(line + 4); n++; continue; }
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        n++;
    }
    fclose(f);
    return n;
}

int main(int argc, char** argv)
{
    (void)argc; (void)argv;
    /* The file's environment has to be there before the layer reads it
     * (PS3_SWITCH_FAULTS), and the layer's folder before the file is read:
     * the folder first, by its known name. */
    chdir("sdmc:/switch/" PS3_SWITCH_NAME);
    add_arg(PS3_SWITCH_NAME);
    const int from_file = read_config();
    ps3_console_init(PS3_SWITCH_NAME);
#ifdef PS3_SWITCH_ARG1
    if (s_argc == 1) add_arg(PS3_SWITCH_ARG1);
#endif
    s_argv[s_argc] = NULL;
    printf("[switch] heap %d MB; %d line(s) of %s.cfg\n", (int)PS3_SWITCH_HEAP_MB, from_file, PS3_SWITCH_NAME);
    for (int i = 1; i < s_argc; i++) printf("[switch] argument %d: %s\n", i, s_argv[i]);

    int rc = 127;
    if (&ps3_switch_program_main) rc = ps3_switch_program_main(s_argc, s_argv);
    else if (&_Z23ps3_switch_program_mainiPPc) rc = _Z23ps3_switch_program_mainiPPc(s_argc, s_argv);
    else printf("[switch] no program was linked in\n");
    exit(rc);
}

#else
typedef int ps3recomp_switch_host_main_unused;
#endif /* __SWITCH__ */
