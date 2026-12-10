// kpm-proparea —— 系统属性区按 uid 虚拟化（只影响目标进程）
//
// 两个 hook：
//   H2  openat      : 目标 uid 打开 /dev/__properties__/<ctx> → 换成我们的 shmem 镜像 fd
//                     （覆盖 popen("getprop") 这类新进程）
//   H1  setresuid   : 目标 uid 的 zygote 子进程在 specialize 时 → 用 vm_mmap(MAP_FIXED)
//                     把继承来的属性区映射换成同一个镜像（覆盖进程内 __system_property_*）
//
// 安全设计（每一处都为了"不把机器搞坏"）：
//   1. fail-closed：配置不全 / 任一符号或 hook 失败 → 整体不生效，模块加载后是空转的；
//   2. 永不写 /dev/__properties__：镜像在 shmem 里，真实属性区一个字节不动；
//   3. 只处理目标 uid，且要求父进程是 zygote；其他进程的 hook 入口只有几次比较就返回；
//   4. 不用 WARN/BUG/panic，不在原子上下文睡眠；所有分配检查 NULL；
//   5. VMA 替换失败 → 立刻用真文件在同地址回滚；回滚也失败 → 只 SIGKILL 当前进程；
//   6. 最多处理 MAX_HITS 个映射，超出就跳过并记日志（宁可不完整，也不冒险）；
//   7. exit 只 unhook + fput，不还原映射（VMA 自己持引用，不会 UAF）。
//
// 配置：/data/adb/modules/sysinfo_prof/kpm.conf
//   uid=10234
//   ctx=u:object_r:build_prop:s0
//   ctx=u:object_r:system_prop:s0
//   ro.build.host=canary-xyz
//
// 构建：make TARGET_COMPILE=aarch64-none-elf- KP_DIR=../KernelPatch
//
// ⚠️ 本机没有 aarch64-none-elf 工具链，此文件未经编译验证；符号名按 GKI 5.10/6.1 写，
//    上机前请按 docs/KPM-上机安全手册.md 的清单核对 kallsyms，并先在测试 APK 上验证。

#include <compiler.h>
#include <kpmodule.h>
#include <linux/printk.h>
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/cred.h>
#include <linux/kstrtox.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/fdtable.h>
#include <linux/shmem_fs.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/mmap_lock.h>
#include <linux/sched/signal.h>
#include <linux/rcupdate.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/uidgid.h>
#include <linux/err.h>
#include <linux/stat.h>
#include <linux/fcntl.h>
#include <uapi/asm-generic/unistd.h>
#include <syscall.h>
#include <kputils.h>

KPM_NAME("kpm-proparea");
KPM_VERSION("0.2.0");
KPM_LICENSE("GPL v2");
KPM_AUTHOR("you");
KPM_DESCRIPTION("per-uid system property area virtualization (openat fd + setresuid vma swap)");

#define PROP_DIR   "/dev/__properties__/"
#define CONF_PATH  "/data/adb/modules/sysinfo_prof/kpm.conf"

#define MAX_CTX   16
#define MAX_KEYS  64
#define MAX_HITS  8
#define CTX_LEN   96
#define KEY_LEN   92
#define VAL_LEN   92

#define PROP_AREA_MAGIC   0x504f5250u
#define PROP_AREA_VERSION 0xfc6ed0abu

struct pimg {
    char ctx[CTX_LEN];          // "u:object_r:build_prop:s0"
    struct file *img;           // shmem 镜像（H1/H2 共用）
    struct file *real;          // 真实属性区文件（匹配 VMA + 回滚）
    struct inode *real_ino;     // 真实 inode（VMA 匹配）
    unsigned long size;
};

static uid_t g_uid;             // 0 = 未配置
static bool g_ready;            // 只有全部就绪才置 true
static struct pimg g_imgs[MAX_CTX];
static int g_nctx;

static char g_keys[MAX_KEYS][KEY_LEN];
static char g_vals[MAX_KEYS][VAL_LEN];
static int g_nkeys;
static char g_ctx_names[MAX_CTX][CTX_LEN];
static int g_nctx_names;

// ------------------------------------------------------------------ utils

static void trim(char *s)
{
    char *p = s;
    size_t n;
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
}

static int read_whole(const char *path, void **out, loff_t *out_len)
{
    struct file *f;
    loff_t sz, pos = 0;
    void *buf;

    f = filp_open(path, O_RDONLY, 0);
    if (IS_ERR(f)) return (int)PTR_ERR(f);

    sz = i_size_read(file_inode(f));
    if (sz <= 0 || sz > (4 << 20)) { filp_close(f, NULL); return -EINVAL; }

    buf = vmalloc(sz);
    if (!buf) { filp_close(f, NULL); return -ENOMEM; }
    if (kernel_read(f, buf, sz, &pos) != sz) {
        vfree(buf); filp_close(f, NULL); return -EIO;
    }
    filp_close(f, NULL);
    *out = buf;
    *out_len = sz;
    return 0;
}

// 在属性区副本里按 4 字节步长找 prop_info.name（96 字节头 + NUL 结尾的名字）
static int patch_key(void *area, loff_t sz, const char *key, const char *val)
{
    size_t klen = strlen(key), vlen = strlen(val);
    loff_t off;

    if (!klen || klen >= KEY_LEN || vlen >= VAL_LEN) return -EINVAL;

    for (off = 96; off + (loff_t)klen + 1 <= sz; off += 4) {
        char *name = (char *)area + off;
        size_t pi;
        u32 serial;

        if (memcmp(name, key, klen) != 0) continue;
        if (name[klen] != 0) continue;

        pi = (size_t)(off - 96);
        memcpy(&serial, (char *)area + pi, sizeof(serial));
        if (serial & (1u << 16)) continue;   // 长属性，跳过
        if (serial & 1) continue;            // 正在写

        memset((char *)area + pi + 4, 0, VAL_LEN);
        memcpy((char *)area + pi + 4, val, vlen);
        // Android 13+：长度在 serial 高 8 位，必须一起改，否则读取按旧长度截断
        serial = ((u32)vlen << 24) | ((serial + 2u) & 0x00FFFFFFu);
        memcpy((char *)area + pi, &serial, sizeof(serial));
        return 0;
    }
    return -ENOENT;
}

static int build_image(const char *ctx)
{
    char path[192];
    void *raw = NULL;
    loff_t sz = 0, pos = 0;
    struct file *img;
    struct inode *ino;
    int i, rc;

    if (g_nctx >= MAX_CTX) return -ENOSPC;

    snprintf(path, sizeof(path), PROP_DIR "%s", ctx);
    rc = read_whole(path, &raw, &sz);
    if (rc) {
        pr_err("proparea: read %s failed %d\n", path, rc);
        return rc;
    }
    if (sz < 4096 || *(u32 *)((char *)raw + 8) != PROP_AREA_MAGIC ||
        *(u32 *)((char *)raw + 12) != PROP_AREA_VERSION) {
        pr_err("proparea: %s is not a prop_area, skip\n", path);
        vfree(raw);
        return -EINVAL;
    }

    for (i = 0; i < g_nkeys; i++) {
        if (patch_key(raw, sz, g_keys[i], g_vals[i]) == 0)
            pr_info("proparea: %s <= %s\n", g_keys[i], g_vals[i]);
    }

    img = shmem_file_setup(ctx, sz, 0);
    if (IS_ERR(img)) { vfree(raw); return (int)PTR_ERR(img); }

    if (kernel_write(img, raw, sz, &pos) != sz) {
        pr_err("proparea: image write failed\n");
        fput(img);
        vfree(raw);
        return -EIO;
    }
    vfree(raw);

    // bionic map_fd_ro()：st_uid==0 && st_gid==0，且不能 group/other 可写
    ino = file_inode(img);
    i_uid_write(ino, 0);
    i_gid_write(ino, 0);
    ino->i_mode = S_IFREG | 0444;

    g_imgs[g_nctx].real = filp_open(path, O_RDONLY, 0);
    if (IS_ERR(g_imgs[g_nctx].real)) {
        g_imgs[g_nctx].real = NULL;
        fput(img);
        return -EIO;
    }
    g_imgs[g_nctx].real_ino = file_inode(g_imgs[g_nctx].real);
    g_imgs[g_nctx].img = img;
    g_imgs[g_nctx].size = (unsigned long)sz;
    strscpy(g_imgs[g_nctx].ctx, ctx, CTX_LEN);
    g_nctx++;
    return 0;
}

// ------------------------------------------------------------------ config

static void load_conf(void)
{
    void *buf = NULL;
    loff_t sz = 0, pos = 0;
    char *line, *nl;
    int i;

    if (read_whole(CONF_PATH, &buf, &sz) != 0) {
        pr_err("proparea: no config " CONF_PATH ", module stays inert\n");
        return;
    }

    line = (char *)buf;
    while (pos < sz) {
        nl = memchr(line, '\n', (size_t)(sz - pos));
        if (nl) *nl = 0;
        trim(line);

        if (line[0] && line[0] != '#') {
            char *eq = strchr(line, '=');
            if (eq) {
                *eq = 0;
                trim(line);
                trim(eq + 1);
                if (!strcmp(line, "uid")) {
                    unsigned long v = 0;
                    if (!kstrtoul(eq + 1, 10, &v)) g_uid = (uid_t)v;
                } else if (!strcmp(line, "ctx")) {
                    // 先记名字，等 key 全部解析完再建镜像（配置里 ctx 可能写在 key 前面）
                    if (g_nctx_names < MAX_CTX)
                        strscpy(g_ctx_names[g_nctx_names++], eq + 1, CTX_LEN);
                } else if (g_nkeys < MAX_KEYS && strlen(line) < KEY_LEN &&
                           strlen(eq + 1) < VAL_LEN) {
                    strscpy(g_keys[g_nkeys], line, KEY_LEN);
                    strscpy(g_vals[g_nkeys], eq + 1, VAL_LEN);
                    g_nkeys++;
                }
            }
        }
        if (!nl) break;
        pos += (loff_t)(nl - line) + 1;
        line = nl + 1;
    }
    vfree(buf);

    // 第二遍：key 已经齐了，再逐个建镜像
    for (i = 0; i < g_nctx_names; i++)
        build_image(g_ctx_names[i]);

    pr_info("proparea: cfg uid=%u ctx=%d keys=%d\n", g_uid, g_nctx, g_nkeys);
}

// ------------------------------------------------------------------ H1: vma swap

static int match_inode(struct inode *ino)
{
    int i;
    if (!ino) return -1;
    for (i = 0; i < g_nctx; i++)
        if (g_imgs[i].real_ino == ino) return i;
    return -1;
}

struct hit {
    unsigned long start;
    unsigned long len;
    int idx;
};

static bool is_zygote_child(void)
{
    struct task_struct *p;
    bool ok = false;

    rcu_read_lock();
    p = rcu_dereference(current->real_parent);
    if (p && !strncmp(p->comm, "zygote", 6)) ok = true;
    rcu_read_unlock();
    return ok;
}

// 把 current->mm 里所有属性区 VMA 换成镜像；失败就地回滚
static void swap_props_vmas(void)
{
    struct mm_struct *mm = current->mm;
    struct vm_area_struct *vma;
    struct hit hits[MAX_HITS];
    int n = 0, i, swapped = 0;
    unsigned long addr = 0;

    if (!mm) return;

    mmap_read_lock(mm);
    while (n < MAX_HITS && (vma = find_vma(mm, addr)) != NULL) {
        addr = vma->vm_end;
        if (!vma->vm_file) continue;
        i = match_inode(file_inode(vma->vm_file));
        if (i < 0) continue;
        hits[n].start = vma->vm_start;
        hits[n].len   = vma->vm_end - vma->vm_start;
        hits[n].idx   = i;
        n++;
    }
    mmap_read_unlock(mm);

    for (i = 0; i < n; i++) {
        unsigned long ret;

        // 长度必须与镜像一致，避免映射越界
        if (hits[i].len > g_imgs[hits[i].idx].size) {
            pr_err("proparea: vma len %lu > img %lu, skip\n",
                   hits[i].len, g_imgs[hits[i].idx].size);
            continue;
        }

        ret = vm_mmap(g_imgs[hits[i].idx].img, hits[i].start, hits[i].len,
                      PROT_READ, MAP_SHARED | MAP_FIXED, 0);
        if (IS_ERR_VALUE(ret)) {
            unsigned long rb;
            pr_err("proparea: swap @%lx failed %ld, rollback\n",
                   hits[i].start, (long)ret);
            rb = vm_mmap(g_imgs[hits[i].idx].real, hits[i].start, hits[i].len,
                         PROT_READ, MAP_SHARED | MAP_FIXED, 0);
            if (IS_ERR_VALUE(rb)) {
                // 映射已经丢了，继续跑一定 SIGSEGV，干净杀掉这个进程
                pr_err("proparea: rollback failed, kill pid %d\n", current->pid);
                send_sig(SIGKILL, current, 1);
                return;
            }
            continue;
        }
        swapped++;
    }

    if (swapped)
        pr_info("proparea: pid %d swapped %d vma(s)\n", current->pid, swapped);
}

static void after_setresuid(hook_fargs3_t *args, void *udata)
{
    (void)udata;
    if (!g_ready) return;
    if ((long)args->ret != 0) return;
    if (__kuid_val(current_uid()) != g_uid) return;
    if (!is_zygote_child()) return;
    swap_props_vmas();
}

// ------------------------------------------------------------------ H2: openat fd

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

static long install_fd(int idx, int flags)
{
    int fd = get_unused_fd_flags(flags & O_CLOEXEC);
    if (fd < 0) return fd;
    get_file(g_imgs[idx].img);
    fd_install(fd, g_imgs[idx].img);
    return fd;
}

static void before_openat(hook_fargs4_t *args, void *udata)
{
    const char __user *fn;
    char path[192];
    int flags, idx;
    long fd;

    (void)udata;
    if (!g_ready) return;
    if (__kuid_val(current_uid()) != g_uid) return;

    fn = (const char __user *)syscall_argn(args, 1);
    if (compat_strncpy_from_user(path, fn, sizeof(path)) <= 0) return;

    idx = match_ctx(path);
    if (idx < 0) return;

    flags = (int)syscall_argn(args, 3);
    fd = install_fd(idx, flags);
    if (fd < 0) return;                  // 装不上就让原 open 继续，不影响正确性

    args->skip_origin = 1;
    args->ret = (uint64_t)fd;
}

// ------------------------------------------------------------------ lifecycle

static void release_all(void)
{
    int i;
    for (i = 0; i < g_nctx; i++) {
        if (g_imgs[i].img) fput(g_imgs[i].img);
        if (g_imgs[i].real) fput(g_imgs[i].real);
        g_imgs[i].img = NULL;
        g_imgs[i].real = NULL;
        g_imgs[i].real_ino = NULL;
    }
    g_nctx = 0;
    g_nctx_names = 0;
    g_nkeys = 0;
    g_uid = 0;
}

static long proparea_init(const char *args, const char *event, void *reserved)
{
    hook_err_t e1, e2;

    load_conf();

    if (!g_uid || !g_nctx || !g_nkeys) {
        pr_err("proparea: config incomplete (uid=%u ctx=%d keys=%d), inert\n",
               g_uid, g_nctx, g_nkeys);
        release_all();
        return 0;                    // 不报错、不 hook，模块加载了但什么都不做
    }

    e1 = hook_syscalln(__NR_openat, 4, before_openat, NULL, NULL);
    if (e1) {
        pr_err("proparea: hook openat failed %d, inert\n", e1);
        release_all();
        return 0;
    }
    e2 = hook_syscalln(__NR_setresuid, 3, NULL, after_setresuid, NULL);
    if (e2) {
        pr_err("proparea: hook setresuid failed %d, unhook openat, inert\n", e2);
        unhook_syscalln(__NR_openat, 4, before_openat, NULL);
        release_all();
        return 0;
    }

    g_ready = true;                  // 两个 hook 都成功才开门
    pr_info("proparea: ready uid=%u ctx=%d keys=%d\n", g_uid, g_nctx, g_nkeys);
    return 0;
}

static long proparea_exit(void *reserved)
{
    g_ready = false;
    unhook_syscalln(__NR_openat, 4, before_openat, NULL);
    unhook_syscalln(__NR_setresuid, 3, NULL, after_setresuid);
    release_all();
    pr_info("proparea: unloaded\n");
    return 0;
}

KPM_INIT(proparea_init);
KPM_EXIT(proparea_exit);
