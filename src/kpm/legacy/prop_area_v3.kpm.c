// kpm-proparea v0.4 —— 按包名虚拟化系统属性区（KernelPatch / KPM）
//
// 配置：/data/adb/kp-next/prop_area.conf
//   package=com.collector.device        # 可多行，KPM 解析 /data/system/packages.list 得 uid
//   ctx=u:object_r:build_prop:s0        # 可多行
//   ro.build.host=canary-kpm            # 字段覆盖
//
// KPM 符号表只含预设导出符号，其余函数用 kallsyms_lookup_name 运行时解析。

#include <compiler.h>
#include <kpmodule.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/kallsyms.h>
#include <ktypes.h>
#include <common.h>
#include <kputils.h>
#include <syscall.h>
#include <asm/current.h>
#include <uapi/asm-generic/unistd.h>

KPM_NAME("kpm-proparea");
KPM_VERSION("0.4.0");
KPM_LICENSE("GPL v2");
KPM_AUTHOR("you");
KPM_DESCRIPTION("per-package system property area virtualization");

#define CONF_PATH  "/data/adb/kp-next/prop_area.conf"
#define PKG_LIST   "/data/system/packages.list"
#define PROP_DIR   "/dev/__properties__/"

#define MAX_CTX   12
#define MAX_KEYS  64
#define MAX_UIDS  16
#define MAX_PKGS  16
#define MAX_HITS  8
#define CTX_LEN   96
#define KEY_LEN   92
#define VAL_LEN   92
#define PKG_LEN   96

#define PROP_AREA_MAGIC   0x504f5250u
#define PROP_AREA_VERSION 0xfc6ed0abu

// BTF 偏移（本机 5.10.149-android13-4-00002-gca169caca7bb）
#define OFF_TASK_MM           0x518
#define OFF_TASK_REAL_PARENT  0x5D8
#define OFF_TASK_COMM         0x790
#define OFF_VMA_START         0x0
#define OFF_VMA_END           0x8
#define OFF_VMA_FILE          0xA0
#define OFF_VMA_FLAGS         0x50
#define OFF_FILE_INODE        0x20
#define OFF_FILE_COUNT        0x38
#define OFF_INODE_MODE        0x0
#define OFF_INODE_UID         0x4
#define OFF_INODE_GID         0x8
#define OFF_INODE_SIZE        0x50

#define K_O_RDONLY   0
#define K_O_CLOEXEC  02000000
#define K_PROT_READ  1
#define K_MAP_SHARED 1
#define K_MAP_FIXED  0x10
#define K_S_IFREG    0100000

// 0 = 只匹配/打日志（安全）；1 = 真正换 fd（当前会让内核崩，待排查）
#ifndef ENABLE_FD_INJECT
#define ENABLE_FD_INJECT 0
#endif

// 1 = 用 replace_fd 在 open 返回后替换文件（推荐）；0 = before_openat 里手工装 fd
#ifndef USE_REPLACE_FD
#define USE_REPLACE_FD 1
#endif

struct file;
struct inode;
struct mm_struct;
struct vm_area_struct;

// ---- 运行时解析的函数指针 ----
static unsigned long (*k_lookup)(const char *);
static struct file *(*p_filp_open)(const char *, int, int);
static int (*p_filp_close)(struct file *, void *);
static long (*p_kernel_read)(struct file *, void *, unsigned long, long long *);
static long (*p_kernel_write)(struct file *, const void *, unsigned long, long long *);
static void *(*p_vmalloc)(unsigned long);
static void (*p_vfree)(const void *);
static struct file *(*p_shmem_file_setup)(const char *, long long, unsigned long);
static int (*p_get_unused_fd_flags)(unsigned int);
static void (*p_fd_install)(unsigned int, struct file *);
static void (*p_fput)(struct file *);
static int (*p_replace_fd)(unsigned int, struct file *, unsigned int);
static struct file *(*p_fget)(unsigned int);
static int (*p_access_process_vm)(struct task_struct *, unsigned long, void *, int, unsigned int);
static void *(*p_find_get_pid)(int);
static struct task_struct *(*p_get_pid_task)(void *, unsigned int);
static void (*p_put_task_struct)(struct task_struct *);
static int g_build_patched;
#define MAX_RANGES 64
static int g_scan_pid;
static unsigned long g_ranges[MAX_RANGES][2];
static int g_nranges;
static int hexval(char ch);
#define MAX_BUILD 8
struct build_ent { char name[24]; char from[96]; char to[96]; };
static struct build_ent g_build[MAX_BUILD];
static int g_nbuild;
static void *g_d_path;
typedef char *(*d_path_fn_t)(const void *, char *, int);
static d_path_fn_t orig_d_path;
static unsigned long (*p_vm_mmap)(struct file *, unsigned long, unsigned long, unsigned long,
                                  unsigned long, unsigned long);
static struct vm_area_struct *(*p_find_vma)(struct mm_struct *, unsigned long);

static int parse_uint(const char *s, unsigned long *out)
{
    unsigned long v = 0;
    int any = 0;
    while (*s == ' ' || *s == '\t') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (unsigned long)(*s - '0'); s++; any = 1; }
    if (!any) return -1;
    *out = v;
    return 0;
}

static inline void *task_mm(void *t) { return *(void **)((char *)t + OFF_TASK_MM); }
static inline void *task_parent(void *t) { return *(void **)((char *)t + OFF_TASK_REAL_PARENT); }
static inline const char *task_comm(void *t) { return (const char *)t + OFF_TASK_COMM; }
static inline struct inode *file_inode_(struct file *f) { return *(struct inode **)((char *)f + OFF_FILE_INODE); }
static inline struct file *vma_file(void *v) { return *(struct file **)((char *)v + OFF_VMA_FILE); }
static inline unsigned long vma_flags(void *v) { return *(unsigned long *)((char *)v + OFF_VMA_FLAGS); }
static inline unsigned long vma_start(void *v) { return *(unsigned long *)((char *)v + OFF_VMA_START); }
static inline unsigned long vma_end(void *v) { return *(unsigned long *)((char *)v + OFF_VMA_END); }
static inline unsigned long inode_size(struct inode *i) { return *(unsigned long *)((char *)i + OFF_INODE_SIZE); }
static inline void get_file_(struct file *f) {
    __atomic_add_fetch((long *)((char *)f + OFF_FILE_COUNT), 1, __ATOMIC_RELAXED);
}
static inline void mark_inode_root(struct inode *i) {
    *(unsigned int *)((char *)i + OFF_INODE_UID) = 0;
    *(unsigned int *)((char *)i + OFF_INODE_GID) = 0;
    *(unsigned short *)((char *)i + OFF_INODE_MODE) = (unsigned short)(K_S_IFREG | 0444);
}

struct pimg {
    char ctx[CTX_LEN];
    struct file *img;
    struct file *real;
    struct inode *real_ino;
    unsigned long size;
};

static struct pimg g_imgs[MAX_CTX];
static int g_nctx;
static char g_keys[MAX_KEYS][KEY_LEN];
static char g_vals[MAX_KEYS][VAL_LEN];
static int g_nkeys;
static char g_pkgs[MAX_PKGS][PKG_LEN];
static int g_npkgs;
static uid_t g_uids[MAX_UIDS];
static int g_nuids;
static char g_ctxs[MAX_CTX][CTX_LEN];
static int g_nctxnames;
static bool g_ready;

/* Build 字段与属性键的对应关系（Android 标准映射） */
struct bmap { const char *prop; const char *field; };
static const struct bmap g_bmap[] = {
    {"ro.product.model", "MODEL"},
    {"ro.product.manufacturer", "MANUFACTURER"},
    {"ro.product.brand", "BRAND"},
    {"ro.product.device", "DEVICE"},
    {"ro.product.name", "PRODUCT"},
    {"ro.product.board", "BOARD"},
    {"ro.hardware", "HARDWARE"},
    {"ro.build.id", "ID"},
    {"ro.build.display.id", "DISPLAY"},
    {"ro.build.fingerprint", "FINGERPRINT"},
    {"ro.build.tags", "TAGS"},
    {"ro.build.type", "TYPE"},
    {"ro.build.host", "HOST"},
    {"ro.build.user", "USER"},
};
#define NBMAP ((int)(sizeof(g_bmap) / sizeof(g_bmap[0])))

static const char *field_to_prop(const char *f)
{
    int i;
    for (i = 0; i < NBMAP; i++)
        if (!strcmp(g_bmap[i].field, f)) return g_bmap[i].prop;
    return 0;
}

static const char *prop_to_field(const char *p)
{
    int i;
    for (i = 0; i < NBMAP; i++)
        if (!strcmp(g_bmap[i].prop, p)) return g_bmap[i].field;
    return 0;
}

static int add_key(const char *k, const char *v)
{
    int i;
    for (i = 0; i < g_nkeys; i++) {
        if (!strcmp(g_keys[i], k)) {
            memset(g_vals[i], 0, VAL_LEN);
            strncat(g_vals[i], v, VAL_LEN - 1);
            return 0;
        }
    }
    if (g_nkeys >= MAX_KEYS) return -1;
    memset(g_keys[g_nkeys], 0, KEY_LEN);
    memset(g_vals[g_nkeys], 0, VAL_LEN);
    strncat(g_keys[g_nkeys], k, KEY_LEN - 1);
    strncat(g_vals[g_nkeys], v, VAL_LEN - 1);
    g_nkeys++;
    return 0;
}

static void trim(char *s)
{
    char *p = s;
    size_t n;
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
}

static void *read_all(const char *path, unsigned long *out_len)
{
    struct file *f;
    unsigned long sz;
    long long pos = 0;
    void *buf;

    f = p_filp_open(path, K_O_RDONLY, 0);
    if (!f || (unsigned long)f >= (unsigned long)-4095) return 0;
    sz = inode_size(file_inode_(f));
    if (sz == 0 || sz > (4u << 20)) { p_filp_close(f, 0); return 0; }
    buf = p_vmalloc(sz);
    if (!buf) { p_filp_close(f, 0); return 0; }
    if (p_kernel_read(f, buf, sz, &pos) != (long)sz) {
        p_vfree(buf);
        p_filp_close(f, 0);
        return 0;
    }
    p_filp_close(f, 0);
    *out_len = sz;
    return buf;
}

static int patch_key(void *area, unsigned long sz, const char *key, const char *val)
{
    size_t klen = strlen(key), vlen = strlen(val);
    unsigned long off;

    if (!klen || klen >= KEY_LEN || vlen >= VAL_LEN) return -1;

    for (off = 96; off + klen + 1 <= sz; off += 4) {
        char *name = (char *)area + off;
        unsigned long pi;
        u32 serial;

        if (memcmp(name, key, klen) != 0) continue;
        if (name[klen] != 0) continue;

        pi = off - 96;
        memcpy(&serial, (char *)area + pi, sizeof(serial));
        if (serial & (1u << 16)) continue;
        if (serial & 1) continue;

        memset((char *)area + pi + 4, 0, VAL_LEN);
        memcpy((char *)area + pi + 4, val, vlen);
        serial = ((u32)vlen << 24) | ((serial + 2u) & 0x00FFFFFFu);
        memcpy((char *)area + pi, &serial, sizeof(serial));
        return 0;
    }
    return -1;
}

static int build_image(const char *ctx)
{
    char path[160];
    unsigned long sz = 0;
    void *raw;
    struct file *img;
    long long pos = 0;
    int i;

    if (g_nctx >= MAX_CTX) return -1;

    memset(path, 0, sizeof(path));
    strncat(path, PROP_DIR, sizeof(path) - 1);
    strncat(path, ctx, sizeof(path) - strlen(path) - 1);

    raw = read_all(path, &sz);
    if (!raw) { pr_err("proparea: read %s failed\n", path); return -1; }
    if (sz < 4096 || *(u32 *)((char *)raw + 8) != PROP_AREA_MAGIC ||
        *(u32 *)((char *)raw + 12) != PROP_AREA_VERSION) {
        pr_err("proparea: %s not a prop_area\n", path);
        p_vfree(raw);
        return -1;
    }
    for (i = 0; i < g_nkeys; i++) {
        size_t kl = strlen(g_keys[i]), vl = strlen(g_vals[i]);
        if (!kl || kl >= KEY_LEN || vl >= VAL_LEN) {
            pr_err("proparea: skip %s (key/value too long)\n", g_keys[i]);
            continue;
        }
        if (patch_key(raw, sz, g_keys[i], g_vals[i]) == 0)
            pr_info("proparea: %s <= %s\n", g_keys[i], g_vals[i]);
    }

    img = p_shmem_file_setup(ctx, (long long)sz, 0);
    if (!img || (unsigned long)img >= (unsigned long)-4095) {
        pr_err("proparea: shmem_file_setup failed\n");
        p_vfree(raw);
        return -1;
    }
    if (p_kernel_write(img, raw, sz, &pos) != (long)sz) {
        pr_err("proparea: image write failed\n");
        p_fput(img);
        p_vfree(raw);
        return -1;
    }
    p_vfree(raw);
    {
        long long zero = 0;
        p_kernel_write(img, raw, 0, &zero);   /* kernel_write 会推进 f_pos，置回 0 */
    }
    mark_inode_root(file_inode_(img));

    g_imgs[g_nctx].real = p_filp_open(path, K_O_RDONLY, 0);
    if (!g_imgs[g_nctx].real || (unsigned long)g_imgs[g_nctx].real >= (unsigned long)-4095) {
        g_imgs[g_nctx].real = 0;
        p_fput(img);
        return -1;
    }
    g_imgs[g_nctx].real_ino = file_inode_(g_imgs[g_nctx].real);
    g_imgs[g_nctx].img = img;
    g_imgs[g_nctx].size = sz;
    memset(g_imgs[g_nctx].ctx, 0, CTX_LEN);
    strncat(g_imgs[g_nctx].ctx, ctx, CTX_LEN - 1);
    pr_info("proparea: image[%d] ctx=%s size=%lu\n", g_nctx, g_imgs[g_nctx].ctx, sz);
    g_nctx++;
    return 0;
}

static void add_uid(uid_t u)
{
    int i;
    for (i = 0; i < g_nuids; i++) if (g_uids[i] == u) return;
    if (g_nuids < MAX_UIDS) g_uids[g_nuids++] = u;
}

static bool uid_target(uid_t u)
{
    int i;
    for (i = 0; i < g_nuids; i++) if (g_uids[i] == u) return true;
    return false;
}

static void resolve_packages(void)
{
    unsigned long sz = 0;
    char *buf, *line, *nl;
    unsigned long pos = 0;
    int i;

    if (!g_npkgs) return;
    buf = read_all(PKG_LIST, &sz);
    if (!buf) { pr_err("proparea: read packages.list failed\n"); return; }
    line = buf;
    while (pos < sz) {
        nl = memchr(line, '\n', sz - pos);
        if (nl) *nl = 0;
        trim(line);
        if (line[0] && line[0] != '#') {
            char *sp = strchr(line, ' ');
            if (sp) {
                *sp = 0;
                for (i = 0; i < g_npkgs; i++) {
                    if (strcmp(line, g_pkgs[i]) == 0) {
                        unsigned long v = 0;
                        if (!parse_uint(sp + 1, &v)) {
                            add_uid((uid_t)v);
                            pr_info("proparea: %s -> uid %lu\n", line, v);
                        }
                    }
                }
            }
        }
        if (!nl) break;
        pos += (unsigned long)(nl - line) + 1;
        line = nl + 1;
    }
    p_vfree(buf);
}

static void free_images(void)
{
    int i;
    for (i = 0; i < g_nctx; i++) {
        if (g_imgs[i].img) p_fput(g_imgs[i].img);
        if (g_imgs[i].real) p_filp_close(g_imgs[i].real, 0);
        g_imgs[i].img = 0;
        g_imgs[i].real = 0;
        g_imgs[i].real_ino = 0;
    }
    g_nctx = 0;
}

static void load_conf(void)
{
    unsigned long sz = 0;
    char *buf, *line, *nl;
    unsigned long pos = 0;
    int i;

    g_nkeys = 0;
    g_npkgs = 0;
    g_nuids = 0;
    g_nctxnames = 0;
    g_nranges = 0;
    g_scan_pid = 0;
    g_nbuild = 0;

    buf = read_all(CONF_PATH, &sz);
    if (!buf) { pr_err("proparea: no config %s\n", CONF_PATH); return; }

    line = buf;
    while (pos < sz) {
        nl = memchr(line, '\n', sz - pos);
        if (nl) *nl = 0;
        trim(line);
        if (line[0] && line[0] != '#') {
            char *eq = strchr(line, '=');
            if (eq) {
                *eq = 0;
                trim(line);
                trim(eq + 1);
                if (strcmp(line, "package") == 0) {
                    if (g_npkgs < MAX_PKGS) {
                        memset(g_pkgs[g_npkgs], 0, PKG_LEN);
                        strncat(g_pkgs[g_npkgs], eq + 1, PKG_LEN - 1);
                        g_npkgs++;
                    }
                } else if (strcmp(line, "uid") == 0) {
                    unsigned long v = 0;
                    if (!parse_uint(eq + 1, &v)) add_uid((uid_t)v);
                } else if (strcmp(line, "pid") == 0) {
                    unsigned long v = 0;
                    if (!parse_uint(eq + 1, &v)) g_scan_pid = (int)v;
                } else if (strcmp(line, "range") == 0) {
                    if (g_nranges < MAX_RANGES) {
                        unsigned long s = 0, e = 0;
                        char *q = eq + 1;
                        int d;
                        while (*q && (d = hexval(*q)) >= 0) { s = s * 16 + (unsigned long)d; q++; }
                        if (*q == '-') {
                            q++;
                            while (*q && (d = hexval(*q)) >= 0) { e = e * 16 + (unsigned long)d; q++; }
                        }
                        if (e > s) {
                            g_ranges[g_nranges][0] = s;
                            g_ranges[g_nranges][1] = e;
                            g_nranges++;
                        }
                    }
                } else if (strcmp(line, "ctx") == 0) {
                    if (g_nctxnames < MAX_CTX) {
                        memset(g_ctxs[g_nctxnames], 0, CTX_LEN);
                        strncat(g_ctxs[g_nctxnames], eq + 1, CTX_LEN - 1);
                        g_nctxnames++;
                    }
                } else if (!strncmp(line, "build.", 6)) {
                    char *dot = strstr(line + 6, ".from");
                    int nmlen = dot ? (int)(dot - (line + 6)) : (int)strlen(line + 6);
                    int idx = -1, i;
                    if (nmlen > 23) nmlen = 23;
                    for (i = 0; i < g_nbuild; i++) {
                        if (!strncmp(g_build[i].name, line + 6, (size_t)nmlen) &&
                            g_build[i].name[nmlen] == 0) { idx = i; break; }
                    }
                    if (idx < 0 && g_nbuild < MAX_BUILD) {
                        idx = g_nbuild++;
                        memset(&g_build[idx], 0, sizeof(g_build[idx]));
                        memcpy(g_build[idx].name, line + 6, (size_t)nmlen);
                    }
                    if (idx >= 0) {
                        if (dot) strncat(g_build[idx].from, eq + 1, sizeof(g_build[idx].from) - 1);
                        else strncat(g_build[idx].to, eq + 1, sizeof(g_build[idx].to) - 1);
                    }
                } else if (g_nkeys < MAX_KEYS && strlen(line) < KEY_LEN &&
                           strlen(eq + 1) < VAL_LEN) {
                    memset(g_keys[g_nkeys], 0, KEY_LEN);
                    memset(g_vals[g_nkeys], 0, VAL_LEN);
                    strncat(g_keys[g_nkeys], line, KEY_LEN - 1);
                    strncat(g_vals[g_nkeys], eq + 1, VAL_LEN - 1);
                    g_nkeys++;
                }
            }
        }
        if (!nl) break;
        pos += (unsigned long)(nl - line) + 1;
        line = nl + 1;
    }
    p_vfree(buf);

    /* build.FIELD=值 自动映射到对应属性键，保证属性区与 Build 一致 */
    for (i = 0; i < g_nbuild; i++) {
        const char *pk;
        if (!g_build[i].name[0] || !g_build[i].to[0]) continue;
        pk = field_to_prop(g_build[i].name);
        if (pk) add_key(pk, g_build[i].to);
    }

    for (i = 0; i < g_nctxnames; i++) build_image(g_ctxs[i]);
    resolve_packages();
    pr_info("proparea: cfg pkgs=%d uids=%d keys=%d ctx=%d\n",
            g_npkgs, g_nuids, g_nkeys, g_nctx);
}

static int match_ctx(const char *path)
{
    const char *base;
    int i;

    if (strncmp(path, PROP_DIR, sizeof(PROP_DIR) - 1) != 0) return -1;
    base = path + sizeof(PROP_DIR) - 1;
    if (!strcmp(base, "properties_serial")) return -1;
    for (i = 0; i < g_nctx; i++)
        if (!strcmp(base, g_imgs[i].ctx)) return i;
    return -1;
}

static void before_readlinkat(hook_fargs4_t *args, void *udata)
{
    const char __user *fn;
    char __user *ubuf;
    char path[192];
    char newp[176];
    const char *p;
    unsigned long fdv;
    int bufsiz, i, len;
    struct file *f;

    (void)udata;
    if (!g_ready || !p_fget) return;
    if (!uid_target(current_uid())) return;

    fn = (const char __user *)syscall_argn(args, 1);
    if (compat_strncpy_from_user(path, fn, sizeof(path)) <= 0) return;
    path[sizeof(path) - 1] = 0;
    if (strstr(path, "/fd/")) pr_info("proparea: rl-any uid=%u %s\n", current_uid(), path);

    p = strstr(path, "/fd/");
    if (!p) return;
    if (parse_uint(p + 4, &fdv) != 0) return;

    f = p_fget((unsigned int)fdv);
    if (!f) return;

    for (i = 0; i < g_nctx; i++) {
        if (f != g_imgs[i].img) continue;
        ubuf = (char __user *)syscall_argn(args, 2);
        bufsiz = (int)syscall_argn(args, 3);
        len = (int)strlen(PROP_DIR) + (int)strlen(g_imgs[i].ctx);
        if (bufsiz > len + 1) {
            strncpy(newp, PROP_DIR, sizeof(newp) - 1);
            newp[sizeof(newp) - 1] = 0;
            strncat(newp, g_imgs[i].ctx, sizeof(newp) - strlen(newp) - 1);
            if (compat_copy_to_user(ubuf, newp, len + 1) == 0) {
                args->ret = (uint64_t)len;
                args->skip_origin = 1;
                pr_info("proparea: readlink %s -> %s uid=%u\n", path, newp, current_uid());
            }
        }
        break;
    }
    p_fput(f);
}
static void after_openat(hook_fargs4_t *args, void *udata)
{
    const char __user *fn;
    char path[192];
    int idx;
    long fd;

    (void)udata;
    if (!g_ready || !p_replace_fd) return;

    fd = (long)args->ret;
    if (fd < 0) return;
    if (!uid_target(current_uid())) return;

    fn = (const char __user *)syscall_argn(args, 1);
    if (compat_strncpy_from_user(path, fn, sizeof(path)) <= 0) return;
    path[sizeof(path) - 1] = 0;
    idx = match_ctx(path);
    if (idx < 0) return;

    get_file_(g_imgs[idx].img);
    if (p_replace_fd((unsigned int)fd, g_imgs[idx].img, 0) < 0) {
        p_fput(g_imgs[idx].img);
        return;
    }
    pr_info("proparea: replaced fd %ld %s uid=%u\n", fd, path, current_uid());
}

// 每次 open 新建一个 shmem 镜像，fd_install 直接消费初始引用；
// 不再手工 get_file/改 f_count（上一版崩溃的嫌疑点）。
static long install_fresh(int idx, int flags)
{
    struct file *img;
    void *buf;
    long long pos = 0;
    unsigned long sz = g_imgs[idx].size;
    long fd;

    if (!sz) return -1;
    img = p_shmem_file_setup(g_imgs[idx].ctx, (long long)sz, 0);
    if (!img || (long)img < 0) return -1;

    buf = p_vmalloc(sz);
    if (!buf) { p_fput(img); return -1; }
    pos = 0;
    if (p_kernel_read(g_imgs[idx].img, buf, sz, &pos) != (long)sz) {
        p_vfree(buf); p_fput(img); return -1;
    }
    pos = 0;
    if (p_kernel_write(img, buf, sz, &pos) != (long)sz) {
        p_vfree(buf); p_fput(img); return -1;
    }
    p_vfree(buf);

    mark_inode_root(file_inode_(img));

    fd = p_get_unused_fd_flags((unsigned int)(flags & K_O_CLOEXEC));
    if (fd < 0) { p_fput(img); return fd; }
    p_fd_install((unsigned int)fd, img);
    return fd;
}

static void before_openat(hook_fargs4_t *args, void *udata)
{
    const char __user *fn;
    char path[192];
    int idx, flags;
    long fd;

    (void)udata;
    if (!g_ready) return;

    fn = (const char __user *)syscall_argn(args, 1);
    if (compat_strncpy_from_user(path, fn, sizeof(path)) <= 0) return;
    path[sizeof(path) - 1] = 0;
    if (!uid_target(current_uid())) return;
    pr_info("proparea: target uid=%u %s\n", current_uid(), path);
    idx = match_ctx(path);
    if (idx < 0) return;

#if ENABLE_FD_INJECT
    flags = (int)syscall_argn(args, 2);   // openat(dfd, path, flags, mode)
    fd = install_fresh(idx, flags);
    if (fd < 0) return;
    pr_info("proparea: %s -> fd %ld uid=%u\n", path, fd, current_uid());
    args->skip_origin = 1;
    args->ret = (uint64_t)fd;
#else
    (void)flags;
    (void)fd;
    pr_info("proparea: hit %s uid=%u (inject off)\n", path, current_uid());
#endif
}

static int match_inode(struct inode *ino)
{
    int i;
    if (!ino) return -1;
    for (i = 0; i < g_nctx; i++)
        if (g_imgs[i].real_ino == ino) return i;
    return -1;
}

static bool is_zygote_child(void)
{
    void *p = task_parent(current);
    if (!p) return false;
    return !strncmp(task_comm(p), "zygote", 6);
}

static void swap_vmas(void)
{
    void *mm = task_mm(current);
    struct vm_area_struct *vma;
    unsigned long addr = 0;
    int n = 0, i;
    struct { unsigned long start, len; int idx; } hits[MAX_HITS];

    if (!mm) return;
    while (n < MAX_HITS && (vma = p_find_vma((struct mm_struct *)mm, addr)) != 0) {
        addr = vma_end(vma);
        i = match_inode(file_inode_(vma_file(vma)));
        if (i < 0) continue;
        hits[n].start = vma_start(vma);
        hits[n].len = vma_end(vma) - vma_start(vma);
        hits[n].idx = i;
        n++;
    }
    for (i = 0; i < n; i++) {
        unsigned long ret;
        if (hits[i].len > g_imgs[hits[i].idx].size) continue;
        ret = p_vm_mmap(g_imgs[hits[i].idx].img, hits[i].start, hits[i].len,
                        K_PROT_READ, K_MAP_SHARED | K_MAP_FIXED, 0);
        if ((long)ret < 0 && (long)ret > -4096)
            pr_err("proparea: vm_mmap @%lx failed %ld\n", hits[i].start, (long)ret);
    }
    if (n) pr_info("proparea: swapped %d vma(s) for uid %u\n", n, current_uid());
}

static int scan_range(struct task_struct *t, unsigned long start, unsigned long end,
                      const char *needle, int nlen, int do_write, const char *repl,
                      unsigned long *total)
{
    const unsigned long chunk = 1UL << 16;
    char *buf = p_vmalloc(chunk);
    unsigned long p;
    int hits = 0;

    if (!buf) return 0;
    for (p = start; p < end; p += chunk) {
        int len = (int)((end - p) < chunk ? (end - p) : chunk);
        int i;
        if (p_access_process_vm(t, p, buf, len, 0x8) != len) continue;
        *total += (unsigned long)len;
        for (i = 0; i + nlen <= len; i++) {
            if (memcmp(buf + i, needle, nlen) != 0) continue;
            pr_info("proparea: scan hit @%lx (%s)%s\n", p + (unsigned long)i, needle,
                    do_write ? " -> write" : "");
            hits++;
            if (do_write &&
                p_access_process_vm(t, p + (unsigned long)i, (void *)repl, nlen, 0x9) != nlen)
                pr_err("proparea: write failed @%lx\n", p + (unsigned long)i);
        }
    }
    p_vfree(buf);
    return hits;
}

#define SCAN_CONF "/data/adb/kp-next/scan.conf"

static int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int read_conf_pid(void)
{
    struct file *f;
    char buf[64];
    long long pos = 0;
    long n;
    unsigned long v = 0;
    int i = 0;

    if (!p_filp_open || !p_kernel_read || !p_filp_close) return -1;
    f = p_filp_open(SCAN_CONF, 0, 0);
    if (!f || (long)f < 0) { pr_err("proparea: scan.conf open %ld\n", (long)f); return -1; }
    n = p_kernel_read(f, buf, sizeof(buf) - 1, &pos);
    p_filp_close(f, 0);
    if (n <= 0) { pr_err("proparea: scan.conf read %ld\n", n); return -1; }
    buf[n] = 0;
    while (buf[i] >= '0' && buf[i] <= '9') { v = v * 10 + (unsigned long)(buf[i] - '0'); i++; }
    return (int)v;
}

static int scan_task(struct task_struct *t, const char *needle, int nlen,
                     int do_write, const char *repl)
{
    struct file *f;
    char *text;
    long long pos = 0;
    long n;
    unsigned long total = 0;
    int hits = 0;
    char *line, *nl;

    if (!p_filp_open || !p_kernel_read || !p_filp_close) return -1;
    f = p_filp_open(SCAN_CONF, 0, 0);
    if (!f || (long)f < 0) { pr_err("proparea: open scan.conf failed\n"); return -1; }
    text = p_vmalloc(1UL << 16);
    if (!text) { p_filp_close(f, 0); return -1; }
    n = p_kernel_read(f, text, (1UL << 16) - 1, &pos);
    p_filp_close(f, 0);
    if (n <= 0) { p_vfree(text); return -1; }
    text[n] = 0;

    line = text;
    nl = strchr(line, '\n');            /* 第一行是 pid，跳过 */
    line = nl ? nl + 1 : 0;
    while (line && *line && hits < 8) {
        unsigned long s = 0, e = 0;
        char *q = line;
        int d;
        nl = strchr(line, '\n');
        if (nl) *nl = 0;
        while (*q && (d = hexval(*q)) >= 0) { s = s * 16 + (unsigned long)d; q++; }
        if (*q == '-') {
            q++;
            while (*q && (d = hexval(*q)) >= 0) { e = e * 16 + (unsigned long)d; q++; }
        }
        if (e > s && (e - s) <= (256UL << 20) && total < (160UL << 20)) {
            hits += scan_range(t, s, e, needle, nlen, do_write, repl, &total);
            pr_info("proparea: range %lx-%lx hits=%d total=%lu\n", s, e, hits, total);
        }
        line = nl ? nl + 1 : 0;
    }
    p_vfree(text);
    return hits;
}

static void after_setresuid(hook_fargs3_t *args, void *udata)
{
    (void)udata;
    if (!g_ready) return;
    if ((long)args->ret != 0) return;
    if (!uid_target(current_uid())) return;
}
static unsigned int rd32(struct task_struct *t, unsigned long a)
{
    unsigned int v = 0;
    if (p_access_process_vm(t, a, &v, 4, 0x8) != 4) return 0;
    return v;
}

static int wr32(struct task_struct *t, unsigned long a, unsigned int v)
{
    return p_access_process_vm(t, a, &v, 4, 0x9) == 4;
}

static unsigned long find_text_in(struct task_struct *t, unsigned long s, unsigned long e,
                                  const char *needle, int nl, int *found)
{
    const unsigned long chunk = 1UL << 16;
    char *buf = p_vmalloc(chunk);
    unsigned long p;
    if (!buf) return 0;
    for (p = s; p < e; p += chunk) {
        int len = (int)((e - p) < chunk ? (e - p) : chunk);
        int i;
        if (p_access_process_vm(t, p, buf, len, 0x8) != len) continue;
        for (i = 0; i + nl <= len; i++) {
            if (memcmp(buf + i, needle, (size_t)nl) != 0) continue;
            *found = 1;
            p_vfree(buf);
            return p + (unsigned long)i;
        }
    }
    p_vfree(buf);
    return 0;
}

static unsigned long find_ptr_in(struct task_struct *t, unsigned long s, unsigned long e,
                                 unsigned int val, unsigned long maxlo, int *found)
{
    const unsigned long chunk = 1UL << 16;
    char *buf = p_vmalloc(chunk);
    unsigned long p;
    if (!buf) return 0;
    for (p = s; p < e; p += chunk) {
        int len = (int)((e - p) < chunk ? (e - p) : chunk);
        int i;
        if (p_access_process_vm(t, p, buf, len, 0x8) != len) continue;
        for (i = 0; i + 4 <= len; i += 4) {
            unsigned int w;
            memcpy(&w, buf + i, 4);
            if (w != val) continue;
            if (p + (unsigned long)i >= maxlo) continue;
            *found = 1;
            p_vfree(buf);
            return p + (unsigned long)i;
        }
    }
    p_vfree(buf);
    return 0;
}

static unsigned long find_scratch(struct task_struct *t, unsigned long s, unsigned long e,
                                  unsigned int klass, int need)
{
    const unsigned long chunk = 1UL << 16;
    char *buf = p_vmalloc(chunk);
    unsigned long p;
    if (!buf) return 0;
    for (p = s; p < e; p += chunk) {
        int len = (int)((e - p) < chunk ? (e - p) : chunk);
        int i;
        if (p_access_process_vm(t, p, buf, len, 0x8) != len) continue;
        for (i = 0; i + 16 + need <= len; i += 8) {
            unsigned int k, l, q;
            int ok = 1;
            memcpy(&k, buf + i, 4);
            if (k != klass) continue;
            memcpy(&l, buf + i + 8, 4);
            if ((int)l < need || (int)l > need + 0x100) continue;
            for (q = 0; q < (unsigned int)need; q++) {
                unsigned char ch = (unsigned char)buf[i + 16 + q];
                if (ch != 0 && (ch < 0x20 || ch > 0x7e)) { ok = 0; break; }
            }
            if (!ok) continue;
            p_vfree(buf);
            return p + (unsigned long)i;
        }
    }
    p_vfree(buf);
    return 0;
}

static int build_apply(struct task_struct *t, struct build_ent *be)
{
    int fl = (int)strlen(be->from), tl = (int)strlen(be->to);
    unsigned long hit = 0, block, slot = 0, cap = 0, scratch;
    unsigned int klass;
    int found = 0, i;

    if (fl < 2 || tl < 1) return 0;
    for (i = 0; i < g_nranges && !found; i++)
        hit = find_text_in(t, g_ranges[i][0], g_ranges[i][1], be->from, fl, &found);
    if (!found) return 0;
    block = hit - 16;
    klass = rd32(t, block);
    if (klass < 0x6f000000 || klass > 0x71200000) return 0;

    found = 0;
    slot = find_ptr_in(t, 0x6f000000UL, 0x71200000UL, (unsigned int)block, 0x71200000UL, &found);
    for (i = 0; i < g_nranges && !found; i++) {
        if (g_ranges[i][0] >= 0x71000000) continue;
        slot = find_ptr_in(t, g_ranges[i][0], g_ranges[i][1], (unsigned int)block, 0x71200000UL, &found);
    }
    if (!found) {
        pr_err("proparea: build %s slot not found for %lx\n", be->name, block);
        return 0;
    }

    {
        unsigned long nb = 0;
        unsigned long a;
        for (a = block + 16; a < block + 0x800; a += 8) {
            if (rd32(t, a) == klass) { nb = a; break; }
        }
        if (nb > block + 16) cap = nb - (block + 16);
    }
    if ((unsigned long)tl <= cap) {
        wr32(t, block + 8, (unsigned int)(tl * 2));
        p_access_process_vm(t, hit, be->to, tl, 0x9);
        pr_info("proparea: build %s inline @%lx cap=%lu\n", be->name, hit, cap);
        return 1;
    }
    scratch = 0;
    for (i = g_nranges - 1; i >= 0 && !scratch; i--)
        scratch = find_scratch(t, g_ranges[i][0], g_ranges[i][1], klass, tl * 2);
    if (!scratch) {
        pr_err("proparea: build %s no scratch len=%d\n", be->name, tl);
        return 0;
    }
    wr32(t, scratch + 8, (unsigned int)(tl * 2));
    p_access_process_vm(t, scratch + 16, be->to, tl, 0x9);
    wr32(t, slot, (unsigned int)scratch);
    pr_info("proparea: build %s retarget slot=%lx -> %s @%lx\n", be->name, slot, be->to, scratch);
    return 1;
}

static int scan_patch_range(struct task_struct *t, unsigned long s, unsigned long e,
                            struct build_ent *be, unsigned long *total)
{
    const unsigned long chunk = 1UL << 16;
    char *buf = p_vmalloc(chunk);
    unsigned long p;
    int hits = 0;
    int fl = (int)strlen(be->from), tl = (int)strlen(be->to);

    if (!buf || fl < 2 || tl < 1 || tl > 8) return 0;
    for (p = s; p < e && hits < 1; p += chunk) {
        int len = (int)((e - p) < chunk ? (e - p) : chunk);
        int i;
        if (p_access_process_vm(t, p, buf, len, 0x8) != len) continue;
        *total += (unsigned long)len;
        for (i = 0; i + fl <= len; i++) {
            unsigned long addr;
            unsigned int l2;
            if (memcmp(buf + i, be->from, (size_t)fl) != 0) continue;
            addr = p + (unsigned long)i;
            l2 = (unsigned int)(tl * 2);
            if (p_access_process_vm(t, addr - 8, &l2, 4, 0x9) != 4) continue;
            if (p_access_process_vm(t, addr, be->to, tl, 0x9) != tl) continue;
            pr_info("proparea: build %s %s -> %s @%lx\n", be->name, be->from, be->to, addr);
            hits++;
        }
    }
    p_vfree(buf);
    return hits;
}

static int read_key_real(const char *key, char *out, int outlen)
{
    int i;
    size_t klen = strlen(key);
    if (!klen || klen >= KEY_LEN || outlen < 2) return -1;
    for (i = 0; i < g_nctx; i++) {
        struct pimg *im = &g_imgs[i];
        void *buf;
        unsigned long off;
        long long pos = 0;
        if (!im->real || im->size < 4096) continue;
        buf = p_vmalloc(im->size);
        if (!buf) continue;
        if (p_kernel_read(im->real, buf, im->size, &pos) != (long)im->size) {
            p_vfree(buf);
            continue;
        }
        for (off = 96; off + klen + 1 <= im->size; off += 4) {
            char *name = (char *)buf + off;
            u32 serial;
            unsigned int vlen;
            if (memcmp(name, key, klen) != 0 || name[klen] != 0) continue;
            memcpy(&serial, (char *)buf + off - 96, 4);
            if (serial & (1u << 16)) continue;
            if (serial & 1) continue;
            vlen = serial >> 24;
            if (vlen >= (unsigned int)outlen) vlen = (unsigned int)outlen - 1;
            memcpy(out, (char *)buf + off - 92, vlen);
            out[vlen] = 0;
            p_vfree(buf);
            return 0;
        }
        p_vfree(buf);
    }
    return -1;
}

static int sync_one(struct task_struct *t, struct build_ent *be)
{
    char real[VAL_LEN];
    struct build_ent tmp;
    const char *prop = field_to_prop(be->name);

    if (!prop || !be->to[0]) return 0;
    if (read_key_real(prop, real, sizeof(real)) == 0 && real[0]) {
        memset(&tmp, 0, sizeof(tmp));
        strncat(tmp.name, be->name, sizeof(tmp.name) - 1);
        strncat(tmp.from, real, sizeof(tmp.from) - 1);
        strncat(tmp.to, be->to, sizeof(tmp.to) - 1);
        if (build_apply(t, &tmp) > 0) return 1;
    }
    memset(&tmp, 0, sizeof(tmp));
    strncat(tmp.name, be->name, sizeof(tmp.name) - 1);
    strncat(tmp.from, be->to, sizeof(tmp.from) - 1);
    strncat(tmp.to, be->to, sizeof(tmp.to) - 1);
    return build_apply(t, &tmp) > 0 ? 1 : 0;
}

static long ctl0(const char *args, char *__user out_msg, int outlen)
{
    (void)out_msg;
    (void)outlen;
    if (!args) return -1;
    if (!strcmp(args, "reload")) {
        free_images();
        load_conf();
        g_ready = (g_nuids > 0 && g_nctx > 0);
        pr_info("proparea: reloaded ready=%d\n", (int)g_ready);
        return 0;
    }
    if (!strcmp(args, "scan") || !strcmp(args, "patch")) {
        int do_write = (args[0] == 'p');
        int i, hits = 0;
        unsigned long total = 0;
        void *pidp;
        struct task_struct *t;

        if (g_scan_pid <= 0 || g_nranges <= 0) {
            pr_err("proparea: no pid/range in conf\n");
            return -1;
        }
        if (!p_find_get_pid || !p_get_pid_task || !p_put_task_struct) return -1;
        pidp = p_find_get_pid(g_scan_pid);
        if (!pidp) { pr_err("proparea: pid %d not found\n", g_scan_pid); return -1; }
        t = p_get_pid_task(pidp, 0);
        if (!t) { pr_err("proparea: no task %d\n", g_scan_pid); return -1; }
        for (i = 0; i < g_nranges && hits < 8 && total < (160UL << 20); i++)
            hits += scan_range(t, g_ranges[i][0], g_ranges[i][1],
                               "Pixel 6", 7, do_write, "Pixel X", &total);
        p_put_task_struct(t);
        pr_info("proparea: %s pid=%d ranges=%d hits=%d total=%lu\n",
                do_write ? "patch" : "scan", g_scan_pid, g_nranges, hits, total);
        return 0;
    }
    if (!strncmp(args, "dump ", 5)) {
        unsigned long a = 0, n = 0;
        char *q = (char *)args + 5;
        int d;
        while (*q && (d = hexval(*q)) >= 0) { a = a * 16 + (unsigned long)d; q++; }
        while (*q == ' ') q++;
        { unsigned long v = 0; while (*q >= '0' && *q <= '9') { v = v * 10 + (unsigned long)(*q - '0'); q++; } n = v; }
        if (!a || n == 0 || n > 256) return -1;
        {
            void *mm = task_mm(current);
            char *buf = p_vmalloc(n);
            void *pidp;
            struct task_struct *t;
            int pidv = g_scan_pid;
            if (!buf) return -1;
            if (pidv <= 0) { p_vfree(buf); return -1; }
            pidp = p_find_get_pid(pidv);
            if (!pidp) { p_vfree(buf); return -1; }
            t = p_get_pid_task(pidp, 0);
            if (!t) { p_vfree(buf); return -1; }
            (void)mm;
            if (p_access_process_vm(t, a, buf, (int)n, 0) == (int)n)
                pr_info("proparea: dump %lx: %*ph\n", a, (int)n, buf);
            else
                pr_err("proparea: dump read failed @%lx\n", a);
            p_put_task_struct(t);
            p_vfree(buf);
        }
        return 0;
    }    if (!strncmp(args, "poke ", 5)) {
        unsigned long a = 0;
        unsigned char bytes[64];
        int n = 0, hi, lo;
        char *q = (char *)args + 5;
        int d;
        while (*q && (d = hexval(*q)) >= 0) { a = a * 16 + (unsigned long)d; q++; }
        while (*q == ' ') q++;
        while (q[0] && q[1] && n < (int)sizeof(bytes)) {
            hi = hexval(q[0]); lo = hexval(q[1]);
            if (hi < 0 || lo < 0) break;
            bytes[n++] = (unsigned char)((hi << 4) | lo);
            q += 2;
        }
        if (!a || !n || g_scan_pid <= 0) return -1;
        {
            void *pidp = p_find_get_pid(g_scan_pid);
            struct task_struct *t;
            if (!pidp) return -1;
            t = p_get_pid_task(pidp, 0);
            if (!t) return -1;
            if (p_access_process_vm(t, a, bytes, n, 0x9) == n)
                pr_info("proparea: poke %lx %d bytes ok\n", a, n);
            else
                pr_err("proparea: poke %lx failed\n", a);
            p_put_task_struct(t);
        }
        return 0;
    }    if (!strcmp(args, "sync")) {
        int i, ok = 0;
        void *pidp;
        struct task_struct *t;
        if (g_scan_pid <= 0) return -1;
        pidp = p_find_get_pid(g_scan_pid);
        if (!pidp) return -1;
        t = p_get_pid_task(pidp, 0);
        if (!t) return -1;
        for (i = 0; i < g_nbuild; i++) {
            if (!g_build[i].name[0] || !g_build[i].to[0]) continue;
            ok += sync_one(t, &g_build[i]);
        }
        p_put_task_struct(t);
        pr_info("proparea: sync applied=%d\n", ok);
        return 0;
    }    if (!strcmp(args, "build")) {
        int i, j, ok = 0;
        unsigned long total = 0;
        void *pidp;
        struct task_struct *t;
        if (g_scan_pid <= 0 || g_nranges <= 0) return -1;
        pidp = p_find_get_pid(g_scan_pid);
        if (!pidp) return -1;
        t = p_get_pid_task(pidp, 0);
        if (!t) return -1;
        for (i = 0; i < g_nbuild; i++) {
            if (!g_build[i].from[0] || !g_build[i].to[0]) continue;
            ok += build_apply(t, &g_build[i]);
        }
        p_put_task_struct(t);
        pr_info("proparea: build applied=%d total=%lu\n", ok, total);
        return 0;
    }    if (!strcmp(args, "disable")) {
        g_ready = false;
        pr_info("proparea: disabled (hooks stay, pass-through)\n");
        return 0;
    }
    if (!strcmp(args, "status")) {
        pr_info("proparea: ready=%d uids=%d keys=%d ctx=%d\n",
                (int)g_ready, g_nuids, g_nkeys, g_nctx);
        return 0;
    }
    return -1;
}

#define RESOLVE(var, name)                                  \
    do {                                                    \
        var = (void *)k_lookup(name);                       \
        if (!var) {                                         \
            pr_err("proparea: resolve %s failed\n", name);  \
            return 0;                                       \
        }                                                   \
    } while (0)

static char *my_d_path(const void *path, char *buf, int buflen)
{
    char *ret;
    char tmp[160];
    int i, plen;

    if (!g_ready) return orig_d_path(path, buf, buflen);   /* 已停用：直接放行 */
    if (!uid_target(current_uid())) return orig_d_path(path, buf, buflen);
    ret = orig_d_path(path, buf, buflen);
    if (!ret || !buf || buflen <= 0 || g_nctx <= 0) return ret;
    plen = (int)strlen(PROP_DIR);
    for (i = 0; i < g_nctx; i++) {
        int cl = (int)strlen(g_imgs[i].ctx);
        int len = plen + cl;
        char *dst;
        if (ret[0] != (char)0x2f) continue;
        if (strncmp(ret + 1, g_imgs[i].ctx, cl) != 0) continue;
        if (strncmp(ret + 1 + cl, " (deleted)", 10) != 0) continue;
        if (len + 1 > buflen || len + 1 > (int)sizeof(tmp)) return ret;
        memcpy(tmp, PROP_DIR, plen);
        memcpy(tmp + plen, g_imgs[i].ctx, cl);
        tmp[len] = 0;
        dst = buf + buflen - len - 1;
        if (dst < buf) return ret;
        memcpy(dst, tmp, len + 1);
        pr_info("proparea: d_path -> %s\n", dst);
        return dst;
    }
    return ret;
}
static long proparea_init(const char *args, const char *event, void *reserved)
{
    hook_err_t e1, e2, e3, e4 = 0;
    (void)args;
    (void)event;
    (void)reserved;

    k_lookup = kallsyms_lookup_name;
    if (!k_lookup) { pr_err("proparea: no kallsyms_lookup_name\n"); return 0; }

    RESOLVE(p_filp_open, "filp_open");
    RESOLVE(p_filp_close, "filp_close");
    RESOLVE(p_kernel_read, "kernel_read");
    RESOLVE(p_kernel_write, "kernel_write");
    RESOLVE(p_vmalloc, "vmalloc");
    RESOLVE(p_vfree, "vfree");
    RESOLVE(p_shmem_file_setup, "shmem_file_setup");
    RESOLVE(p_get_unused_fd_flags, "get_unused_fd_flags");
    RESOLVE(p_fd_install, "fd_install");
    RESOLVE(p_fput, "fput");
    RESOLVE(p_replace_fd, "replace_fd");
    RESOLVE(p_fget, "fget");
    RESOLVE(p_access_process_vm, "access_process_vm");
    RESOLVE(p_find_get_pid, "find_get_pid");
    RESOLVE(p_get_pid_task, "get_pid_task");
    RESOLVE(p_put_task_struct, "put_task_struct");
    RESOLVE(p_vm_mmap, "vm_mmap");
    RESOLVE(p_find_vma, "find_vma");

    load_conf();
    if (!g_nuids || !g_nctx || !g_nkeys) {
        pr_err("proparea: incomplete uids=%d ctx=%d keys=%d\n", g_nuids, g_nctx, g_nkeys);
        free_images();
        return 0;
    }

#if USE_REPLACE_FD
    e1 = hook_syscalln(__NR_openat, 4, 0, after_openat, 0);
    e2 = hook_syscalln(__NR_readlinkat, 4, before_readlinkat, 0, 0);
#else
    e1 = hook_syscalln(__NR_openat, 4, before_openat, 0, 0);
    e2 = 0;
#endif
    if (e1) { pr_err("proparea: hook openat failed %d\n", (int)e1); free_images(); return 0; }

    e3 = hook_syscalln(__NR_setresuid, 3, 0, after_setresuid, 0);
    if (e3) pr_err("proparea: hook setresuid failed %d\n", (int)e3);

    g_d_path = (void *)k_lookup("d_path");
    if (g_d_path) {
        e4 = hook(g_d_path, (void *)my_d_path, (void **)&orig_d_path);
        pr_info("proparea: hook d_path=%d\n", (int)e4);
    }

    pr_info("proparea: hooks openat=%d readlinkat=%d setresuid=%d\n", (int)e1, (int)e2, (int)e3);
    g_ready = true;
    pr_info("proparea: ready uids=%d ctx=%d keys=%d\n", g_nuids, g_nctx, g_nkeys);
    return 0;
}

static long proparea_exit(void *reserved)
{
    (void)reserved;
    g_ready = false;
#if USE_REPLACE_FD
    unhook_syscalln(__NR_openat, 0, after_openat);
    unhook_syscalln(__NR_readlinkat, before_readlinkat, 0);
#else
    unhook_syscalln(__NR_openat, before_openat, 0);
#endif
    unhook_syscalln(__NR_setresuid, 0, after_setresuid);
    if (g_d_path) unhook(g_d_path);
    free_images();
    pr_info("proparea: unloaded\n");
    return 0;
}

KPM_INIT(proparea_init);
KPM_CTL0(ctl0);
KPM_EXIT(proparea_exit);
