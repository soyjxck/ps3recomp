/* Run in an empty temporary directory. Link with trophy_pack.c. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <io.h>
#define HOST_MKDIR _mkdir
#else
#include <unistd.h>
#include <dirent.h>
#define HOST_MKDIR(p) mkdir(p,0700)
#endif
#include "../../network/trophy_pack.h"
static char s_save_root[] = "sandbox";
static void ensure_dirs(const char* p) { HOST_MKDIR(p); }
#if defined(PS3RECOMP_HOST_CONSOLE) && !defined(_WIN32)
/* Simulate a mount that fails to set ENOENT, and a genuinely inaccessible slot. */
static int deny_slot;
static int console_lstat(const char* path, struct stat* st)
{
    if (deny_slot && !strcmp(path,"sandbox/slot")) { errno=EACCES; return -1; }
    int rc = lstat(path,st);
    if (rc && errno == ENOENT) errno = 0;
    return rc;
}
#define lstat console_lstat
#endif
#include "../save_transaction.inc"

static void put(const char* path, int c)
{
    FILE* f = fopen(path,"wb");
    assert(f && fputc(c,f)==c && sd_finish(f,1));
}

static void check(const char* path, int c)
{
    FILE* f = fopen(path,"rb");
    assert(f && fgetc(f)==c && !fclose(f));
}

int main(void)
{
    char stage[1024],old[1024];
    const char* live = "sandbox/slot";
    assert(!HOST_MKDIR(s_save_root));
    assert(sd_recover() && sd_dir(live)==0);
    assert(sd_stage("slot",live,stage,old));
    put("sandbox/.ps3-new/slot/DATA",1);
    assert(sd_publish(live,stage,old));
    assert(sd_recover() && sd_dir(live)==1);
#if defined(PS3RECOMP_HOST_CONSOLE) && !defined(_WIN32)
    deny_slot=1;
    assert(sd_dir(live)==-1);
    deny_slot=0;
#endif
    check("sandbox/slot/DATA",1);
    put("sandbox/slot/DATA",1);
    put("sandbox/slot/PARAM.SFO",2);
    assert(sd_stage("slot",live,stage,old));
    put("sandbox/.ps3-new/slot/DATA",3);
    assert(sd_move(live,old));
    assert(sd_recover());
    check("sandbox/slot/DATA",1);
    check("sandbox/slot/PARAM.SFO",2);
    assert(!sd_publish(live,"sandbox/missing",old));
    check("sandbox/slot/DATA",1);
    assert(sd_publish(live,stage,old));
    check("sandbox/slot/DATA",3);
    check("sandbox/slot/PARAM.SFO",2);

    TrophyUnlocks a={0},b={0},out;
    a.unlocked[1]=1;
    a.at[1]=100;
    b.unlocked[2]=1;
    assert(!trophy_unlocks_save("progress",&a,"test"));
    assert(!rename("progress","hidden") && !HOST_MKDIR("progress"));
    assert(trophy_unlocks_load("progress",&out));
    assert(trophy_unlocks_save("progress",&b,"test"));
    assert(!SD_RMDIR("progress") && !rename("hidden","progress"));
    assert(!trophy_unlocks_save("progress",&b,"test"));
    assert(!trophy_unlocks_load("progress",&out) && out.at[1]==100 && out.unlocked[2]);
    assert(!trophy_unlocks_load("progress.bak",&out) && out.at[1]==100 && !out.unlocked[2]);
    put("progress",'{');
    assert(trophy_unlocks_save("progress",&b,"test"));
    check("progress",'{');
    puts("Save rollback, interrupted rename, trophy retry and backup passed");
}
