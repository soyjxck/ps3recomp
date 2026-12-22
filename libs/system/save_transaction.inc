/* Save slots are flat. Keep the original slot name in both hidden roots
 * so PARAM.SFO names the final directory. Never follow links while copying
 * or cleaning a transaction. */
#ifdef _WIN32
#define SD_RMDIR _rmdir
#else
#include <fcntl.h>
#define SD_RMDIR rmdir
#endif

static int sd_finish(FILE* f, int ok)
{
    if (fflush(f) || ferror(f)) ok = 0;
#ifdef _WIN32
    if (ok && _commit(_fileno(f))) ok = 0;
#else
    if (ok && fsync(fileno(f))) ok = 0;
#endif
    if (!ok) fprintf(stderr, "[cellSaveData] write/flush failed (errno=%d)\n", errno);
    if (fclose(f) != 0) {
        fprintf(stderr, "[cellSaveData] close failed (errno=%d)\n", errno);
        return 0;
    }
    return ok;
}

static int sd_dir(const char* path)
{
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    if (a == INVALID_FILE_ATTRIBUTES)
        return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND ? 0 : -1;
    return (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT) ? 1 : -1;
#else
    struct stat st;
    if (lstat(path, &st)) {
        const int error = errno;
        if (error == ENOENT) return 0;
#ifdef PS3RECOMP_HOST_CONSOLE
        /* Some console mounts do not report POSIX ENOENT for an absent
         * entry. Confirm absence by listing the parent. Never infer it
         * from a failed lookup of an existing or unreadable entry. */
        char parent[1024];
        const char* slash = strrchr(path, '/');
        if (slash && slash != path && (size_t)(slash-path) < sizeof(parent)) {
            memcpy(parent, path, slash-path);
            parent[slash-path] = 0;
            DIR* d = opendir(parent);
            if (d) {
                struct dirent* e;
                do {
                    errno = 0;
                    e = readdir(d);
                } while (e && strcmp(e->d_name, slash+1));
                int absent = !e && !errno;
                if (!closedir(d) && absent) {
                    printf("[cellSaveData] confirmed missing '%s' (lstat errno=%d)\n", path, error);
                    return 0;
                }
            }
        }
#endif
        fprintf(stderr, "[cellSaveData] lstat '%s' failed (errno=%d)\n", path, error);
        errno = error;
        return -1;
    }
    return S_ISDIR(st.st_mode) ? 1 : -1;
#endif
}

static int sd_sync_dir(const char* dir)
{
#ifndef _WIN32
    int fd = open(dir, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "[cellSaveData] open directory '%s' failed (errno=%d)\n", dir, errno);
        return 0;
    }
    int ok = fsync(fd) == 0 || errno == EINVAL;
    if (!ok) fprintf(stderr, "[cellSaveData] sync directory '%s' failed (errno=%d)\n", dir, errno);
    close(fd);
    return ok;
#else
    (void)dir;
    return 1;
#endif
}

static int sd_move(const char* a, const char* b)
{
#ifdef _WIN32
    return MoveFileExA(a,b,MOVEFILE_WRITE_THROUGH) != 0;
#else
    if (!rename(a,b)) return 1;
    fprintf(stderr, "[cellSaveData] rename '%s' to '%s' failed (errno=%d)\n", a, b, errno);
    return 0;
#endif
}

static int sd_copy(const char* from, const char* to)
{
    FILE* in = fopen(from,"rb");
    if (!in) return 0;
    FILE* out = fopen(to,"wb");
    if (!out) { fclose(in); return 0; }
    char block[16384];
    size_t n;
    int ok = 1;
    while ((n=fread(block,1,sizeof block,in)) != 0)
        if (fwrite(block,1,n,out) != n) { ok=0; break; }
    if (ferror(in)) ok=0;
    if (fclose(in)) ok=0;
    return sd_finish(out,ok);
}

enum sd_action { SD_COPY, SD_CLEAN, SD_RECOVER };
static int sd_walk(const char* dir, const char* dest, enum sd_action action)
{
    int exists = sd_dir(dir);
    if (exists != 1) return exists == 0 && action != SD_COPY;
    int ok = 1;
    char a[1024], b[1024];
#ifdef _WIN32
    WIN32_FIND_DATAA data;
    if (snprintf(a,sizeof a,"%s\\*",dir) >= (int)sizeof a) return 0;
    HANDLE h = FindFirstFileA(a,&data);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        const char* name = data.cFileName;
#else
    DIR* d = opendir(dir);
    if (!d) return 0;
    for (;;) {
        errno = 0;
        struct dirent* entry = readdir(d);
        if (!entry) { if (errno) ok=0; break; }
        const char* name = entry->d_name;
#endif
        if (!strcmp(name,".") || !strcmp(name,"..")) continue;
        if (snprintf(a,sizeof a,"%s/%s",dir,name) >= (int)sizeof a ||
            snprintf(b,sizeof b,"%s/%s",dest,name) >= (int)sizeof b) { ok=0; break; }
        if (action == SD_RECOVER) {
            int live = sd_dir(b);
            if (sd_dir(a)!=1 || live<0 || (!live && (!sd_move(a,b) || !sd_sync_dir(dest)))) { ok=0; break; }
            continue;
        }
#ifdef _WIN32
        if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) { ok=0; break; }
#else
        struct stat st;
        if (lstat(a,&st) || !S_ISREG(st.st_mode)) { ok=0; break; }
#endif
        if (action==SD_COPY ? !sd_copy(a,b) : remove(a)!=0) { ok=0; break; }
#ifdef _WIN32
    } while (FindNextFileA(h,&data));
    if (GetLastError()!=ERROR_NO_MORE_FILES) ok=0;
    FindClose(h);
#else
    }
    closedir(d);
#endif
    return ok;
}

static int sd_recover(void)
{
    char old[1024];
    return snprintf(old,sizeof old,"%s/.ps3-old",s_save_root)<(int)sizeof old &&
           sd_walk(old,s_save_root,SD_RECOVER);
}

static int sd_clear(const char* path)
{
    return !sd_dir(path) || (sd_walk(path,"",SD_CLEAN) && SD_RMDIR(path)==0);
}

static int sd_stage(const char* name, const char* live, char* stage, char* old)
{
    char parent[1024];
    snprintf(parent,sizeof parent,"%s/.ps3-new",s_save_root);
    ensure_dirs(parent);
    if (sd_dir(parent)!=1) return 0;
    snprintf(stage,1024,"%s/%s",parent,name);
    snprintf(parent,sizeof parent,"%s/.ps3-old",s_save_root);
    ensure_dirs(parent);
    if (sd_dir(parent)!=1) return 0;
    snprintf(old,1024,"%s/%s",parent,name);
    if (!sd_clear(stage) || HOST_MKDIR(stage)) return 0;
    return !sd_dir(live) || sd_walk(live,stage,SD_COPY);
}

static int sd_publish(const char* live, const char* stage, const char* old)
{
    char parent[1024];
    snprintf(parent,sizeof parent,"%s/.ps3-old",s_save_root);
    if (!sd_sync_dir(stage) || !sd_clear(old)) return 0;
    int had = sd_dir(live);
    if (had<0 || (had && !sd_move(live,old))) return 0;
    if (!sd_sync_dir(parent) || !sd_sync_dir(s_save_root) || !sd_move(stage,live)) {
        if (had) sd_move(old,live);
        return 0;
    }
    if (!sd_sync_dir(s_save_root)) return 0;
    if (had) sd_clear(old);
    SD_RMDIR(parent);
    snprintf(parent,sizeof parent,"%s/.ps3-new",s_save_root);
    SD_RMDIR(parent);
    return 1;
}
