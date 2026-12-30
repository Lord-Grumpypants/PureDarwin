#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <lzma.h>

#define CACHE "/Library/UpdateCache"
#define MANIFEST CACHE "/manifest"
#define SIGNATURE CACHE "/manifest.sig"
#define ARCHIVE CACHE "/update.tar.xz"
#define STAGING CACHE "/staging"
#define BACKUP CACHE "/rollback"
#define JOURNAL CACHE "/transaction"
#define TRUSTED_KEY "/System/Library/PrivateFrameworks/PDUpdate.framework/Resources/update-ed25519.pub"
#define MAX_MANIFEST 4096
#define MAX_ARCHIVE (8ULL * 1024ULL * 1024ULL * 1024ULL)
#define MAX_OPS 200000
#define MAX_JOURNAL (64U * 1024U * 1024U)
#define OBSOLETE STAGING "/System/Library/PDUpdate/obsolete"

static const char *roots[] = { "System", "usr", "bin", "sbin", "etc", "Applications" };

static void message(const char *s) { (void)write(2, s, strlen(s)); }
static int run(const char *path, char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) { execv(path, argv); _exit(127); }
    int status;
    while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
static int exists(const char *p) { struct stat st; return lstat(p, &st) == 0; }
static int remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode))
        return unlink(path);
    DIR *dir = opendir(path);
    if (!dir) return -1;
    struct dirent *entry;
    int result = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        char child[PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) >= (int)sizeof(child) ||
            remove_tree(child) != 0) {
            result = -1;
            break;
        }
    }
    if (closedir(dir) != 0) result = -1;
    if (result == 0 && rmdir(path) != 0) result = -1;
    return result;
}
static int sync_dir(const char *p)
{
    int fd = open(p, O_RDONLY);
    if (fd < 0) return -1;
    int r = fsync(fd); close(fd); return r;
}
static int read_file(const char *path, unsigned char **out, size_t *length, size_t maximum)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > maximum) { close(fd); errno = EINVAL; return -1; }
    size_t n = (size_t)st.st_size;
    unsigned char *p = malloc(n + 1);
    if (!p) { close(fd); return -1; }
    size_t done = 0;
    while (done < n) {
        ssize_t r = read(fd, p + done, n - done);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { free(p); close(fd); errno = EIO; return -1; }
        done += (size_t)r;
    }
    close(fd); p[n] = 0; *out = p; *length = n; return 0;
}
static int parse_manifest(const unsigned char *p, size_t n, unsigned char digest[32], uint64_t *size, char *build, size_t build_cap)
{
    if (!n || n >= MAX_MANIFEST || memchr(p, 0, n)) return -1;
    char *copy = strndup((const char *)p, n), *save = NULL;
    if (!copy) return -1;
    char *line = strtok_r(copy, "\n", &save);
    if (!line) { free(copy); return -1; }
    int v2 = strcmp(line, "PDUPDATE2") == 0;
    if (!v2 && strcmp(line, "PDUPDATE1")) { free(copy); return -1; }
#if defined(__arm64__) || defined(__aarch64__)
    const char *native_arch = "arm64";
#elif defined(__x86_64__)
    const char *native_arch = "x86_64";
#else
    const char *native_arch = "unsupported";
#endif
    char arch[16] = {0};
    snprintf(arch, sizeof(arch), "%s", native_arch);
    int hash = 0, bytes = 0, version = 0, arch_found = 0, build_found = 0, url = 0;
    while ((line = strtok_r(NULL, "\n", &save))) {
        if (!strncmp(line, "version=", 8) && !version && line[8]) version = 1;
        else if (!strncmp(line, "arch=", 5) && !arch_found && v2) {
            const char *value = line + 5;
            if ((strcmp(value, "x86_64") && strcmp(value, "arm64")) || strcmp(value, native_arch)) {
                free(copy); return -1;
            }
            snprintf(arch, sizeof(arch), "%s", value);
            arch_found = 1;
        }
        else if (!strncmp(line, "build=", 6) && !build_found) {
            const char *value = line + 6;
            size_t n = strlen(value);
            if (!n || n >= build_cap) { free(copy); return -1; }
            for (size_t i = 0; i < n; i++) {
                char c = value[i];
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
                    free(copy); return -1;
                }
            }
            memcpy(build, value, n + 1);
            build_found = 1;
        }
        else if (!strncmp(line, "sha256=", 7) && !hash && strlen(line + 7) == 64) {
            for (int i=0;i<32;i++) { unsigned v; if (sscanf(line+7+i*2,"%2x",&v)!=1) { free(copy); return -1; } digest[i]=(unsigned char)v; }
            hash=1;
        } else if (!strncmp(line, "size=", 5) && !bytes) {
            char *end=NULL; unsigned long long v=strtoull(line+5,&end,10);
            if (!end || *end || !v || v>MAX_ARCHIVE) { free(copy); return -1; }
            *size=(uint64_t)v; bytes=1;
        } else if (!strncmp(line, "url=", 4) && !url) {
            const char *prefix = "https://github.com/Lord-Grumpypants/PureDarwin/releases/download/";
            const char *value = line + 4;
            size_t prefix_len = strlen(prefix), value_len = strlen(value);
            const char *slash = value_len > prefix_len ? strchr(value + prefix_len, '/') : NULL;
            char expected_asset[64];
            if (v2) snprintf(expected_asset, sizeof(expected_asset), "/update-%s.tar.xz", arch);
            else snprintf(expected_asset, sizeof(expected_asset), "/update.tar.xz");
            if ((v2 && !arch_found) || (!v2 && strcmp(native_arch, "x86_64")) ||
                strncmp(value, prefix, prefix_len) || !slash || slash == value + prefix_len ||
                strcmp(slash, expected_asset)) { free(copy); return -1; }
            for (const char *q = value + prefix_len; q < slash; q++)
                if (!((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') ||
                      (*q >= '0' && *q <= '9') || *q == '.' || *q == '_' || *q == '-')) {
                    free(copy); return -1;
                }
            url = 1;
        } else { free(copy); return -1; }
    }
    free(copy); return hash && bytes && version && (v2 ? arch_found : !strcmp(native_arch, "x86_64")) && build_found && url ? 0 : -1;
}
static int installed_build(char *out,size_t cap)
{
    FILE *fp=fopen("/System/Library/CoreServices/SystemVersion.plist","r");
    if(!fp)return -1;
    char line[512];int key_found=0,result=-1;
    while(fgets(line,sizeof(line),fp)){
        if(!key_found){if(strstr(line,"<key>ProductBuildVersion</key>"))key_found=1;continue;}
        char *start=strstr(line,"<string>"),*end=start?strstr(start+8,"</string>"):NULL;
        if(!start||!end)break;
        size_t n=(size_t)(end-(start+8));
        if(!n||n>=cap)break;
        memcpy(out,start+8,n);out[n]=0;result=0;break;
    }
    fclose(fp);return result;
}
static int verify_signature(const unsigned char *m,size_t ml,const unsigned char *s,size_t sl)
{
    if (sl!=64) return 0;
    FILE *fp=fopen(TRUSTED_KEY,"rb"); if(!fp) return 0;
    EVP_PKEY *key=PEM_read_PUBKEY(fp,NULL,NULL,NULL); fclose(fp);
    if(!key || EVP_PKEY_id(key)!=EVP_PKEY_ED25519) { EVP_PKEY_free(key); return 0; }
    EVP_MD_CTX *ctx=EVP_MD_CTX_new();
    int ok=ctx && EVP_DigestVerifyInit(ctx,NULL,NULL,NULL,key)==1 && EVP_DigestVerify(ctx,s,sl,m,ml)==1;
    EVP_MD_CTX_free(ctx); EVP_PKEY_free(key); return ok;
}
static int verify_archive(const unsigned char expected[32],uint64_t size)
{
    int fd=open(ARCHIVE,O_RDONLY|O_NOFOLLOW); if(fd<0) return 0;
    struct stat st; if(fstat(fd,&st)||!S_ISREG(st.st_mode)||(uint64_t)st.st_size!=size){close(fd);return 0;}
    EVP_MD_CTX *ctx=EVP_MD_CTX_new(); if(!ctx||EVP_DigestInit_ex(ctx,EVP_sha256(),NULL)!=1){EVP_MD_CTX_free(ctx);close(fd);return 0;}
    unsigned char b[65536],actual[EVP_MAX_MD_SIZE]; unsigned al=0; int ok=1;
    for(;;){ssize_t n=read(fd,b,sizeof(b));if(n<0&&errno==EINTR)continue;if(n<0){ok=0;break;}if(!n)break;if(EVP_DigestUpdate(ctx,b,(size_t)n)!=1){ok=0;break;}}
    if(ok&&(EVP_DigestFinal_ex(ctx,actual,&al)!=1||al!=32||CRYPTO_memcmp(actual,expected,32)))ok=0;
    EVP_MD_CTX_free(ctx);close(fd);return ok;
}
static int decompress_xz(void)
{
    int in=open(ARCHIVE,O_RDONLY|O_NOFOLLOW); if(in<0)return -1;
    char tmp[] = CACHE "/payload.tar.XXXXXX"; int out=mkstemp(tmp);
    if(out<0){close(in);return -1;} (void)fchmod(out,0600);
    lzma_stream z=LZMA_STREAM_INIT;
    if(lzma_stream_decoder(&z,UINT64_MAX,LZMA_CONCATENATED)!=LZMA_OK){close(in);close(out);unlink(tmp);return -1;}
    unsigned char ib[65536],ob[65536]; int eof=0,ok=1; lzma_action act=LZMA_RUN;
    for(;;){
        if(!z.avail_in&&!eof){ssize_t n=read(in,ib,sizeof(ib));if(n<0&&errno==EINTR)continue;if(n<0){ok=0;break;}if(!n){eof=1;act=LZMA_FINISH;}z.next_in=ib;z.avail_in=(size_t)n;}
        z.next_out=ob;z.avail_out=sizeof(ob);lzma_ret rc=lzma_code(&z,act);size_t n=sizeof(ob)-z.avail_out,off=0;
        while(off<n){ssize_t w=write(out,ob+off,n-off);if(w<0&&errno==EINTR)continue;if(w<=0){ok=0;break;}off+=(size_t)w;}
        if(!ok)break;if(rc==LZMA_STREAM_END)break;if(rc!=LZMA_OK){ok=0;break;}
    }
    lzma_end(&z);close(in);if(fsync(out))ok=0;close(out);
    if(!ok){unlink(tmp);return -1;} if(rename(tmp,CACHE "/verified.tar")){unlink(tmp);return -1;}return 0;
}
static int allowed_path(const char *p);

/* Resolve relative links from their parent; absolute links from the image root. */
static int allowed_symlink_target(const char *member, const char *target)
{
    if (!member || !target || !*target || strstr(target, "//"))
        return 0;

    char resolved[PATH_MAX];
    size_t used = 0;
    int absolute = target[0] == '/';
    if (!absolute) {
        const char *slash = strrchr(member, '/');
        size_t parent_len = slash ? (size_t)(slash - member) : 0;
        if (parent_len >= sizeof(resolved)) return 0;
        if (parent_len) {
            memcpy(resolved, member, parent_len);
            used = parent_len;
        }
    }
    resolved[used] = 0;

    /* A single leading slash means the target is rooted inside the image. */
    const char *part = absolute ? target + 1 : target;
    if (!*part) return 0;
    while (*part) {
        const char *end = strchr(part, '/');
        size_t n = end ? (size_t)(end - part) : strlen(part);
        if (!n || (n == 1 && part[0] == '.')) {
            /* Ignore "." components. */
        } else if (n == 2 && part[0] == '.' && part[1] == '.') {
            if (!used) return 0;
            char *last = strrchr(resolved, '/');
            used = last ? (size_t)(last - resolved) : 0;
            resolved[used] = 0;
        } else {
            if (used + (used ? 1 : 0) + n >= sizeof(resolved)) return 0;
            if (used) resolved[used++] = '/';
            memcpy(resolved + used, part, n);
            used += n;
            resolved[used] = 0;
        }
        if (!end) break;
        part = end + 1;
    }
    return allowed_path(resolved);
}

static int allowed_path(const char *p)
{
    if (!p || !*p || p[0] == '/' || strstr(p, "../") ||
        !strcmp(p, "..") || strstr(p, "/..") || strstr(p, "//")) return 0;
    if(!strncmp(p,"Applications",12)&&(p[12]==0||p[12]=='/')){
        /* Permit explicit parent directories, but files must remain inside an .app bundle. */
        if(!p[12]||!p[13])return 1;
        size_t path_len = strlen(p);
        if (p[path_len - 1] == '/') return 1;
        const char *component=p+13;
        while(*component){
            const char *slash=strchr(component,'/');
            size_t n=slash?(size_t)(slash-component):strlen(component);
            if(n>4&&!memcmp(component+n-4,".app",4))return 1;
            if(!slash)return 0;
            component=slash+1;
        }
        return 0;
    }
    for(size_t i=0;i<sizeof(roots)/sizeof(roots[0]);i++){
        size_t n=strlen(roots[i]); if(!strncmp(p,roots[i],n)&&(p[n]==0||p[n]=='/'))return 1;
    }
    return 0;
}

/* Inspect archive names before extraction; only known system roots are accepted. */
static int check_tar_names(void)
{
    int fds[2];
    if (pipe(fds) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return -1; }
    if (pid == 0) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
        close(fds[1]);
        execl("/usr/bin/tar", "tar", "-tf", CACHE "/verified.tar", (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    FILE *fp = fdopen(fds[0], "r");
    if (!fp) { close(fds[0]); (void)waitpid(pid, NULL, 0); return -1; }
    char line[PATH_MAX + 2];
    int ok = 1, count = 0;
    while (fgets(line, sizeof(line), fp)) {
        size_t n = strlen(line);
        if (n && line[n - 1] == '\n') line[--n] = 0;
        char *link = strstr(line, " -> ");
        int path_ok = 0;
        if (link) {
            *link = 0;
            path_ok = allowed_path(line) && allowed_symlink_target(line, link + 4);
            *link = ' ';
        } else {
            path_ok = allowed_path(line);
        }
        if (!n || n >= PATH_MAX || !path_ok) {
            char diagnostic[PATH_MAX + 96];
            (void)snprintf(diagnostic, sizeof(diagnostic),
                           "pd-update-installer: rejected archive path: %s\n", line);
            message(diagnostic);
            ok = 0;
            break;
        }
        if (++count > 200000) {
            message("pd-update-installer: archive contains too many entries\n");
            ok = 0;
            break;
        }
    }
    if (ferror(fp)) ok = 0;
    fclose(fp);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) return -1;
    return ok && WIFEXITED(status) && WEXITSTATUS(status) == 0 && count > 0 ? 0 : -1;
}
static int append_journal(char kind,const char *root)
{
    int fd=open(JOURNAL,O_WRONLY|O_CREAT|O_APPEND,0600);if(fd<0)return -1;
    char line[PATH_MAX+8];int n=snprintf(line,sizeof(line),"%c %s\n",kind,root);
    int ok=write(fd,line,(size_t)n)==n&&fsync(fd)==0;close(fd);return ok?0:-1;
}
static int g_ops;
static uint64_t g_file_total, g_file_done;

static int safe_tree_path(const char *p);

/* A journal line is "<K> <relative path>"; K is E (replaced), N (new), D (removed) or C (commit). */
static int journal_valid(const char *op)
{
    if (!op[0] || op[1] != ' ') return 0;
    if (op[0] == 'C') return 1;
    if (op[0] != 'E' && op[0] != 'N' && op[0] != 'D') return 0;
    return safe_tree_path(op + 2) && strcmp(op + 2, "Applications");
}
/* Journal paths may include implicit Applications parent directories. */
static int safe_tree_path(const char *p)
{
    if (!p || !*p || p[0]=='/' || strstr(p,"../") || !strcmp(p,"..") ||
        strstr(p,"/..") || strstr(p,"//")) return 0;
    return !strncmp(p,"Applications/",13) || allowed_path(p);
}

/* mkdir -p for the parent directories of an absolute path */
static int mkparents(const char *path)
{
    char tmp[PATH_MAX];
    if (strlcpy(tmp, path, sizeof(tmp)) >= sizeof(tmp)) return -1;
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(tmp, 0700) && errno != EEXIST) return -1;
        struct stat st;
        if (lstat(tmp, &st) || !S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) return -1;
        *p = '/';
    }
    return 0;
}
static int rollback(void)
{
    unsigned char *buf = NULL;
    size_t len = 0;
    if (read_file(JOURNAL, &buf, &len, MAX_JOURNAL)) return errno == ENOENT ? 0 : -1;
    int torn = len && buf[len - 1] != '\n', rc = -1;
    char **ops = calloc(MAX_OPS + 1, sizeof(*ops));
    if (!ops) { free(buf); return -1; }
    size_t n = 0;
    char *save = NULL;
    for (char *l = strtok_r((char *)buf, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        if (n >= MAX_OPS) goto out;
        ops[n++] = l;
    }
    /* A torn final record was never fully written, so its operation never started. */
    if (torn && n) n--;
    for (size_t i = 0; i < n; i++) if (!journal_valid(ops[i])) goto out;
    /* A durable C record is the transaction commit point: nothing to undo. */
    if (!(n && ops[n - 1][0] == 'C')) {
        for (size_t i = n; i-- > 0; ) {
            if (ops[i][0] == 'C') continue;
            const char *rel = ops[i] + 2;
            char live[PATH_MAX], saved[PATH_MAX];
            if (snprintf(live, sizeof(live), "/%s", rel) >= (int)sizeof(live) ||
                snprintf(saved, sizeof(saved), BACKUP "/%s", rel) >= (int)sizeof(saved)) goto out;
            if (ops[i][0] == 'N') {
                if (remove_tree(live)) goto out;
            } else if (exists(saved)) {
                if (remove_tree(live) || rename(saved, live)) goto out;
            }
        }
    }
    if (remove_tree(BACKUP) || remove_tree(STAGING)) goto out;
    if (unlink(JOURNAL) && errno != ENOENT) goto out;
    (void)sync_dir(CACHE);
    rc = 0;
out:
    free(ops);
    free(buf);
    return rc;
}
/*
 * Directories remain in place. Each leaf is installed with rename(2), so
 * existing mappings retain the old inode and later opens see the new file.
 */
static int count_staged_files(const char *path, uint64_t *total)
{
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        if (*total == UINT64_MAX) return -1;
        ++*total;
        return 0;
    }
    DIR *dir = opendir(path);
    if (!dir) return -1;
    struct dirent *entry;
    int rc = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char child[PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) >= (int)sizeof(child) ||
            count_staged_files(child, total) != 0) { rc = -1; break; }
    }
    if (closedir(dir) != 0) rc = -1;
    return rc;
}

static int count_obsolete_files(uint64_t *total)
{
    unsigned char *buf = NULL;
    size_t len = 0;
    if (read_file(OBSOLETE, &buf, &len, 65536)) return errno == ENOENT ? 0 : -1;
    char *save = NULL;
    for (char *line = strtok_r((char *)buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char live[PATH_MAX];
        if (snprintf(live, sizeof(live), "/%s", line) >= (int)sizeof(live)) { free(buf); return -1; }
        if (exists(live)) { if (*total == UINT64_MAX) { free(buf); return -1; } ++*total; }
    }
    free(buf);
    return 0;
}

static void emit_file_progress(void)
{
    unsigned percent = g_file_total ? (unsigned)((g_file_done * 100) / g_file_total) : 100;
    char line[256];
    (void)snprintf(line, sizeof(line), "PDUPDATE:progress:%u:Installing files (%llu of %llu)\n",
                   percent, (unsigned long long)g_file_done, (unsigned long long)g_file_total);
    message(line);
}

static int prepare_file_progress(void)
{
    g_file_total = g_file_done = 0;
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); ++i) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), STAGING "/%s", roots[i]) >= (int)sizeof(path)) return -1;
        if (exists(path) && count_staged_files(path, &g_file_total) != 0) return -1;
    }
    if (count_obsolete_files(&g_file_total) != 0 || !g_file_total) return -1;
    emit_file_progress();
    return 0;
}
static int install_node(const char *rel, int *count)
{
    char staged[PATH_MAX], live[PATH_MAX], saved[PATH_MAX];
    struct stat st;
    if (snprintf(staged,sizeof(staged),STAGING "/%s",rel)>=(int)sizeof(staged) ||
        snprintf(live,sizeof(live),"/%s",rel)>=(int)sizeof(live) ||
        snprintf(saved,sizeof(saved),BACKUP "/%s",rel)>=(int)sizeof(saved) ||
        lstat(staged,&st)) return -1;

    if (!(S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) && !allowed_path(rel)) return -1;

    if (S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
        struct stat dst;
        if (lstat(live,&dst)==0) {
            if (!S_ISDIR(dst.st_mode) || S_ISLNK(dst.st_mode)) return -1;
        } else {
            if (errno!=ENOENT || ++g_ops>=MAX_OPS-1 || append_journal('N',rel) ||
                mkparents(live) || mkdir(live,0700) ||
                chown(live,st.st_uid,st.st_gid) || chmod(live,st.st_mode&07777))
                return -1;
        }
        DIR *dir=opendir(staged);
        if(!dir)return -1;
        struct dirent *e; int rc=0;
        while((e=readdir(dir))!=NULL) {
            if(!strcmp(e->d_name,".")||!strcmp(e->d_name,".."))continue;
            char child[PATH_MAX];
            int n=snprintf(child,sizeof(child),"%s/%s",rel,e->d_name);
            if(n<0||n>=(int)sizeof(child)||!safe_tree_path(child)||install_node(child,count)){
                rc=-1;break;
            }
        }
        if(closedir(dir))rc=-1;
        if(!rc)(*count)++;
        return rc;
    }

    if(++g_ops>=MAX_OPS-1)return -1;
    int had=exists(live);
    if(append_journal(had?'E':'N',rel)||mkparents(live))return -1;
    if(had&&(mkparents(saved)||link(live,saved)))return -1;
    if(rename(staged,live))return -1;
    char parent[PATH_MAX];
    if(strlcpy(parent,live,sizeof(parent))>=sizeof(parent))return -1;
    char *slash=strrchr(parent,'/');
    if(slash&&slash!=parent)*slash=0;else strcpy(parent,"/");
    if(sync_dir(parent))return -1;
    (*count)++;
    if (++g_file_done > g_file_total) return -1;
    emit_file_progress();
    return 0;
}
static int install_tree(const char *root,int *count)
{
    char staged[PATH_MAX];
    if(snprintf(staged,sizeof(staged),STAGING "/%s",root)>=(int)sizeof(staged))return -1;
    return exists(staged)?install_node(root,count):0;
}
/* Payload may list system apps that no longer ship, one "Applications/<name>.app" per line. */
static int remove_obsolete(int *count)
{
    unsigned char *buf = NULL;
    size_t len = 0;
    if (read_file(OBSOLETE, &buf, &len, 65536)) return errno == ENOENT ? 0 : -1;
    int rc = 0;
    char *save = NULL;
    for (char *l = strtok_r((char *)buf, "\n", &save); l && !rc; l = strtok_r(NULL, "\n", &save)) {
        size_t n = strlen(l);
        char live[PATH_MAX], saved[PATH_MAX];
        if (n < 18 || strncmp(l, "Applications/", 13) || strcmp(l + n - 4, ".app") ||
            strchr(l + 13, '/') || !allowed_path(l) ||
            snprintf(live, sizeof(live), "/%s", l) >= (int)sizeof(live) ||
            snprintf(saved, sizeof(saved), BACKUP "/%s", l) >= (int)sizeof(saved)) { rc = -1; break; }
        if (!exists(live)) continue;
        if (++g_ops >= MAX_OPS - 1 || append_journal('D', l) ||
            mkparents(saved) || rename(live, saved)) { rc = -1; break; }
        (*count)++;
        if (++g_file_done > g_file_total) { rc = -1; break; }
        emit_file_progress();
    }
    free(buf);
    (void)sync_dir("/Applications");
    return rc;
}
static int apply_update(void)
{
    if(exists(JOURNAL)&&rollback())return -1;
    g_ops=0;
    if(remove_tree(STAGING)||remove_tree(BACKUP)||mkdir(STAGING,0700)||mkdir(BACKUP,0700))return -1;
    char *const tarv[]={"/usr/bin/tar","-xf",CACHE "/verified.tar","-C",STAGING,NULL};
    if(run("/usr/bin/tar",tarv)!=0)return -1;
    if (prepare_file_progress() != 0) return -1;
    int count=0;
    if(remove_obsolete(&count))return -1;
    for(size_t i=0;i<sizeof(roots)/sizeof(roots[0]);i++)
        if(install_tree(roots[i],&count))return -1;
    if(!count || g_file_done != g_file_total || sync_dir("/") || sync_dir(CACHE)) return -1;
    if(append_journal('C',"committed"))return -1;
    message("PDUPDATE:complete:100:Update committed; cleaning transaction data\n");
    if(remove_tree(BACKUP)||remove_tree(STAGING)||unlink(JOURNAL)) {
        message("PDUPDATE:warning:0:Update committed; deferred cleanup will run at next startup\n");
        return 0;
    }
    (void)sync_dir(CACHE);
    return 0;
}
int main(void)
{
    if(geteuid()!=0){message("pd-update-installer: must run as root\n");return 2;}
    unsigned char *m=NULL,*s=NULL,digest[32];size_t ml=0,sl=0;uint64_t size=0;
    char build[128],current[128];
    if(exists(JOURNAL)&&rollback()){
        message("pd-update-installer: interrupted transaction recovery failed\n");return 1;
    }
    if(read_file(MANIFEST,&m,&ml,MAX_MANIFEST)||read_file(SIGNATURE,&s,&sl,64)){
        free(m);free(s);message("pd-update-installer: missing update metadata\n");return 1;
    }
    message("PDUPDATE:stage:5:Verifying signed update manifest\\n");
    if(!verify_signature(m,ml,s,sl)||parse_manifest(m,ml,digest,&size,build,sizeof(build))){
        free(m);free(s);message("pd-update-installer: signature or manifest rejected\n");return 1;
    }
    free(m);free(s);
    message("PDUPDATE:stage:15:Verifying archive SHA-256\\n");
    if(installed_build(current,sizeof(current))||!strcmp(build,current)||
       !verify_archive(digest,size)){
        message("pd-update-installer: update validation failed\\n");return 1;
    }
    message("PDUPDATE:stage:30:Decompressing and validating archive\\n");
    if(decompress_xz()||check_tar_names()){
        message("pd-update-installer: update validation failed\n");return 1;
    }
    message("PDUPDATE:stage:55:Applying update transaction\\n");
    if(apply_update()){
        message("pd-update-installer: installation failed; rolling back\n");
        if(rollback()){message("pd-update-installer: rollback failed; manual recovery required\n");return 1;}
        (void)unlink(CACHE "/pending");return 1;
    }
    (void)unlink(CACHE "/pending");(void)unlink(MANIFEST);(void)unlink(SIGNATURE);
    (void)unlink(ARCHIVE);(void)unlink(CACHE "/verified.tar");(void)sync_dir(CACHE);
    message("pd-update-installer: update installed; reboot only if required\n");
    return 0;
}
