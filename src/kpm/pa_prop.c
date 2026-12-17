// pa_prop.c —— 属性采集 hook
//
// 单 App 模式（scope=app）两条路径：
//   1) 进程内继承的映射：目标进程第一次进 setresuid/setuid/prctl/openat 钩子时，
//      用 find_vma 找到 /dev/__properties__/<ctx> 的只读 VMA，以 do_mmap(MAP_FIXED)
//      换成假镜像 —— 之后反射、__system_property_get/find/read/read_callback 都读假值
//   2) 之后新 open 属性区的（exec 出来的子进程、直接 open 的工具）：after_openat
//      用 replace_fd 换成每次新建的假镜像（独立 f_pos）
// 整机模式（scope=all）：不走 fd 替换，见 pa_image.c 的 patch_real_areas()
//   —— 在 zygote 启动前直接改真实属性区（tmpfs 共享页）
//
// 另外：
//   readlink("/proc/self/fd/N")  -> before_readlinkat 还原原路径
//   d_path（/proc/self/maps）    -> inline hook，去掉 " (deleted)"
#include "prop_area.h"

void *g_d_path;
d_path_fn_t orig_d_path;

/* 作用域判定：整机模式不需要 fd 替换（真实区已经改过），init 永远排除——
 * init 是属性区写者，换它的映射 setprop 就写进匿名文件。 */
static void *g_init_task;
static bool scope_match(void)
{
    if (!g_init_task) g_init_task = (void *)kallsyms_lookup_name("init_task");
    if (g_init_task && (void *)current == g_init_task) return false;
    if (g_scope_all) return false;          /* 整机走真实区改写，不做 fd 替换 */
    return uid_target(current_uid());
}

/* ---------- 单 App：把继承自 zygote 的真实属性区 VMA 换成假镜像 ----------
 * App 从 zygote fork 后，属性区的 mmap 是继承来的，bionic 之后直接读这块
 * 内存，不再走 openat。这里在目标 uid 进程第一次进 openat 钩子时，读它自己的
 * /proc/self/maps，把路径是 /dev/__properties__/<ctx> 的只读共享 VMA 用
 * vm_mmap(MAP_FIXED) 换成缓存里的假镜像；之后进程内的 __system_property_get /
 * __system_property_find / __system_property_read / read_callback 全部读到假值。
 * Build.* 静态字段另由 buildmem 的字符串 patch 处理。 */
/* 每个已替换过的进程记一条：mm 指针 + 第一条被替换 VMA 的起始地址 + 假镜像 inode。
 * mm 指针会被内核复用（旧进程退出后新进程可能拿到同一地址），所以判定“已换过”
 * 时不能只比 mm，还要校验该地址上的 VMA 现在确实指向我们的假镜像 inode。 */
struct swap_rec { void *mm; unsigned long start; unsigned long ino; };
static struct swap_rec g_swaps[64];
static volatile int g_nswaps;
static volatile int g_swap_lock;
static volatile int g_rec_lock;

void pa_prop_reset_after_fork(void)
{
    __atomic_store_n(&g_swap_lock, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_rec_lock, 0, __ATOMIC_RELEASE);
}

static void rec_lock(void) { while (__atomic_exchange_n(&g_rec_lock, 1, __ATOMIC_ACQUIRE)) { } }
static void rec_unlock(void) { __atomic_store_n(&g_rec_lock, 0, __ATOMIC_RELEASE); }

static void swap_rec_add(void *mm, unsigned long start, unsigned long ino)
{
    int i, n;
    if (!mm || !start) return;
    rec_lock();
    n = g_nswaps;
    if (n > 64) n = 64;
    for (i = 0; i < n; i++) if (g_swaps[i].mm == mm) break;
    if (i == n) {
        if (n < 64) { i = n; g_nswaps = n + 1; }
        else {
            memmove(&g_swaps[0], &g_swaps[1], sizeof(g_swaps[0]) * 63);
            i = 63;
        }
    }
    g_swaps[i].mm = mm;
    g_swaps[i].start = start;
    g_swaps[i].ino = ino;
    rec_unlock();
}

/* 这个 mm 之前是否已经换好、且现在仍然有效 */
static int swap_rec_valid(void *mm)
{
    void *rmm = 0;
    unsigned long rstart = 0, rino = 0;
    int i, n, ok = 0;
    if (!mm) return 0;
    rec_lock();
    n = g_nswaps;
    if (n > 64) n = 64;
    for (i = 0; i < n; i++) {
        if (g_swaps[i].mm == mm) {
            rmm = g_swaps[i].mm;
            rstart = g_swaps[i].start;
            rino = g_swaps[i].ino;
            break;
        }
    }
    rec_unlock();
    if (!rmm || !rstart || !p_find_vma || !p_down_read) return 0;
    {
        struct vm_area_struct *vma;
        struct file *f;
        struct inode *ino;
        p_down_read((char *)rmm + OFF_MM_MMAP_LOCK);
        vma = p_find_vma((struct mm_struct *)rmm, rstart);
        if (vma && vma_start(vma) == rstart) {
            f = vma_file(vma);
            if (f) {
                ino = file_inode_(f);
                if (ino && (unsigned long)ino == rino) ok = 1;
            }
        }
        p_up_read((char *)rmm + OFF_MM_MMAP_LOCK);
    }
    return ok;
}

static unsigned long hex_ul(const char *s, const char **end)
{
    unsigned long v = 0;
    int d;
    while ((d = hexval(*s)) >= 0) { v = v * 16 + (unsigned long)d; s++; }
    *end = s;
    return v;
}

static int swap_one_range(void *mm, unsigned long start, unsigned long end, int idx,
                          unsigned long *ino_out)
{
    struct file *img;
    unsigned long len = end - start;
    unsigned long ret, populate = 0;
    struct { void *next, *prev; } uf;
    if (len == 0 || len > g_imgs[idx].size) return 0;
    img = img_ref_slot(idx);
    if (!img) return 0;
    /* 直接调 do_mmap 绕过 vm_mmap_pgoff 里的 security_mmap_file：假镜像在 tmpfs 上，
     * enforcing 下 untrusted_app 直接 map 会被拒（EACCES）。这里已持当前 mm 写锁。 */
    uf.next = &uf; uf.prev = &uf;
    p_down_write((char *)mm + OFF_MM_MMAP_LOCK);
    ret = p_do_mmap(img, start, len, K_PROT_READ, K_MAP_SHARED | K_MAP_FIXED,
                    0, &populate, &uf);
    p_up_write((char *)mm + OFF_MM_MMAP_LOCK);
    if ((long)ret < 0 && (long)ret > -4096) {
        p_fput(img);
        pr_err("proparea: swap do_mmap @%lx len=%lu failed %ld\n", start, len, (long)ret);
        return 0;
    }
    if (ino_out) {
        struct inode *ino = file_inode_(img);
        if (ino) *ino_out = (unsigned long)ino;
    }
    p_fput(img);
    pr_info("proparea: swapped vma @%lx-%lx ctx=%s\n", start, end, g_imgs[idx].ctx);
    return 1;
}

static int match_vma_inode(struct vm_area_struct *vma)
{
    struct file *f = vma_file(vma);
    struct inode *ino;
    int i;
    if (!f) return -1;
    ino = file_inode_(f);
    if (!ino) return -1;
    if (vma_flags(vma) & 2) return -1;      /* VM_WRITE：别动写映射 */
    for (i = 0; i < g_nctx && i < MAX_CTX; i++) {
        if (!__atomic_load_n(&g_imgs[i].ready, __ATOMIC_ACQUIRE)) continue;
        if (g_imgs[i].real_ino == ino) return i;
    }
    return -1;
}

static void swap_inherited_vmas(void)
{
    void *mm = task_mm(current);
    struct vm_area_struct *vma;
    struct { unsigned long start, end; int idx; } hits[64];
    int n = 0, i, ok = 0, left = 0, done = 0;
    unsigned long addr = 0, first_ino = 0;

    if (!mm || !p_find_vma || !p_do_mmap || !p_down_read || !p_up_read) return;
    if (swap_rec_valid(mm)) return;
    if (__atomic_exchange_n(&g_swap_lock, 1, __ATOMIC_ACQ_REL)) return;
    /* 等锁期间另一个线程可能已经换好了 */
    if (swap_rec_valid(mm)) { __atomic_store_n(&g_swap_lock, 0, __ATOMIC_RELEASE); return; }
    /* reload 清空缓存窗口：镜像还不齐，什么都不记，等下一次钩子重试 */
    if (!img_all_config_ready()) { __atomic_store_n(&g_swap_lock, 0, __ATOMIC_RELEASE); return; }

    p_down_read((char *)mm + OFF_MM_MMAP_LOCK);
    while (n < 64) {
        vma = p_find_vma((struct mm_struct *)mm, addr);
        if (!vma) break;
        addr = vma_end(vma);
        if (addr == 0) break;
        i = match_vma_inode(vma);
        if (i >= 0) {
            hits[n].start = vma_start(vma);
            hits[n].end = addr;
            hits[n].idx = i;
            n++;
        }
    }
    p_up_read((char *)mm + OFF_MM_MMAP_LOCK);

    for (i = 0; i < n; i++)
        ok += swap_one_range(mm, hits[i].start, hits[i].end, hits[i].idx,
                             i == 0 ? &first_ino : 0);

    if (n > 0 && ok == n) {
        /* 复查：不能因为 reload 在扫描中途清缓存而漏掉真实 VMA */
        addr = 0;
        p_down_read((char *)mm + OFF_MM_MMAP_LOCK);
        while (left < 64) {
            vma = p_find_vma((struct mm_struct *)mm, addr);
            if (!vma) break;
            addr = vma_end(vma);
            if (addr == 0) break;
            if (match_vma_inode(vma) >= 0) left++;
        }
        p_up_read((char *)mm + OFF_MM_MMAP_LOCK);
        if (left == 0 && img_all_config_ready()) {
            swap_rec_add(mm, hits[0].start, first_ino);
            done = 1;
        }
    }
    __atomic_store_n(&g_swap_lock, 0, __ATOMIC_RELEASE);
    if (n > 0)
        pr_info("proparea: vma swap uid=%u hits=%d ok=%d left=%d%s\n",
                current_uid(), n, ok, left, done ? " done" : " retry");
}

/* 早期触发点：App 进程从 zygote fork 出来后，在真正跑到业务代码之前一定会
 * 经过 setuid/setresuid（切到 App uid）或 prctl（设置进程名）。在这些 syscall
 * 的 after 钩子里做 VMA 替换，比等 openat 更早，保证进程内第一次读属性之前
 * 继承的映射已经换好。 */
void after_priv_change(hook_fargs4_t *args, void *udata)
{
    (void)args;
    (void)udata;
    if (!g_ready || g_scope_all) return;
    if (!scope_match()) return;
    swap_inherited_vmas();
}

/* clone 返回后：只在子进程重置模块自己的自旋锁（父进程 fork 时可能正持有） */
void after_clone(hook_fargs4_t *args, void *udata)
{
    (void)udata;
    if ((long)args->ret != 0) return;
    pa_img_reset_after_fork();
    pa_prop_reset_after_fork();
}

/* openat 之后：把 fd 指向的“真实属性区文件”换成缓存里的假镜像。
 * 只用于单 App 模式；整机模式直接改真实区，不需要这一步。 */
void after_openat(hook_fargs4_t *args, void *udata)
{
    const char __user *fn;
    char path[192];
    const char *base;
    struct file *nf;
    long fd;
    int flags;

    (void)udata;
    if (!g_ready || !p_replace_fd) return;

    fd = (long)args->ret;
    if (fd < 0) return;
    if (!scope_match()) return;

    /* 单 App 模式：目标进程第一次进 syscall 时，把它从 zygote 继承的真实
     * 属性区 VMA 换成假镜像（否则进程内 __system_property_get/find/read
     * 一直读继承下来的真实页，openat 钩子根本没机会触发）。 */
    if (!g_scope_all) swap_inherited_vmas();

    /* 只换「只读」打开：写打开的多半是厂商 HAL，换掉会撞 SELinux */
    flags = (int)syscall_argn(args, 2);
    if ((flags & 3) != 0) return;

    fn = (const char __user *)syscall_argn(args, 1);
    if (compat_strncpy_from_user(path, fn, sizeof(path)) <= 0) return;
    path[sizeof(path) - 1] = 0;
    if (strncmp(path, PROP_DIR, sizeof(PROP_DIR) - 1) != 0) return;
    base = path + sizeof(PROP_DIR) - 1;
    if (!base[0] || strlen(base) >= CTX_LEN) return;
    if (!strcmp(base, "properties_serial") || !strcmp(base, "property_info")) return;

    /* 每次 open 都造一份独立的镜像文件：缓存镜像的 struct file 是共享的，
     * f_pos 也共享；App 用 read() 读完一次后 f_pos 停在结尾，别的进程/下一次
     * read 就会读到 EOF（FileInputStream 直接 NOTFOUND）。独立镜像还能让
     * SELinux 认为该 tmpfs 文件属于调用者（appdomain_tmpfs），enforcing 下能 mmap。 */
    nf = build_fresh(base);
    if (!nf) return;
    if (p_replace_fd((unsigned int)fd, nf, 0) < 0) {
        p_fput(nf);
        return;
    }
    p_fput(nf);   /* replace_fd 内部已 get_file，装 fd 的那份引用归 fd 持有 */
}

/* openat 之前：不做任何注入/放行。
 * 保持 SELinux 的正常判定：正常 App 打不开的属性上下文就不去动它，
 * 避免一个本该被拒绝的访问突然成功而被检测。 */
void before_openat(hook_fargs4_t *args, void *udata)
{
    (void)args;
    (void)udata;
}

// readlinkat("/proc/self/fd/N")：把假 inode 的路径还原成正常属性区路径
void before_readlinkat(hook_fargs4_t *args, void *udata)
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
    if (!scope_match()) return;

    fn = (const char __user *)syscall_argn(args, 1);
    if (compat_strncpy_from_user(path, fn, sizeof(path)) <= 0) return;
    path[sizeof(path) - 1] = 0;

    p = strstr(path, "/fd/");
    if (!p) return;
    if (parse_uint(p + 4, &fdv) != 0) return;

    f = p_fget((unsigned int)fdv);
    if (!f) return;

    for (i = 0; i < g_nctx && i < MAX_CTX; i++) {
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
            }
        }
        break;
    }
    p_fput(f);
}

// d_path inline hook：把 ".../xxx (deleted)" 还原，防止用 maps 判断是否被替换
char *my_d_path(const void *path, char *buf, int buflen)
{
    char *ret;
    char tmp[160];
    int i, plen;

    if (!g_ready) return orig_d_path(path, buf, buflen);   // 已停用：直接放行
    if (!scope_match()) return orig_d_path(path, buf, buflen);
    ret = orig_d_path(path, buf, buflen);
    /* d_path 失败时返回 ERR_PTR（例如 -ENAMETOOLONG = 0xffffffffffffffdc），
     * 直接解引用 ret[0] 会触发内核 panic，必须先拦掉。 */
    if (!ret || (unsigned long)ret >= (unsigned long)-4095) return ret;
    if (!buf || buflen <= 0 || g_nctx <= 0) return ret;
    plen = (int)strlen(PROP_DIR);
    for (i = 0; i < g_nctx && i < MAX_CTX; i++) {
        int cl = (int)strlen(g_imgs[i].ctx);
        int len = plen + cl;
        char *dst;
        if (!__atomic_load_n(&g_imgs[i].ready, __ATOMIC_ACQUIRE)) continue;
        if (ret[0] != (char)0x2f) continue;
        if ((unsigned long)(ret - buf) + 1 + cl + 10 > (unsigned long)buflen) continue;
        if (strncmp(ret + 1, g_imgs[i].ctx, cl) != 0) continue;
        if (strncmp(ret + 1 + cl, " (deleted)", 10) != 0) continue;
        if (len + 1 > buflen || len + 1 > (int)sizeof(tmp)) return ret;
        memcpy(tmp, PROP_DIR, plen);
        memcpy(tmp + plen, g_imgs[i].ctx, cl);
        tmp[len] = 0;
        dst = buf + buflen - len - 1;
        if (dst < buf) return ret;
        memcpy(dst, tmp, len + 1);
        return dst;
    }
    return ret;
}
