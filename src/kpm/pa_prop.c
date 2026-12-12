// pa_prop.c —— 属性采集 hook
//
// 三条采集路径都在这里挡住：
//   1) open("/dev/__properties__/...")  -> after_openat + replace_fd 换成假镜像
//   2) readlink("/proc/self/fd/N")      -> before_readlinkat 还原成原路径
//   3) d_path（/proc/self/maps、seq_path）-> inline hook，去掉 " (deleted)"
#include "prop_area.h"

void *g_d_path;
d_path_fn_t orig_d_path;

static int match_inode(struct inode *ino)
{
    int i;
    if (!ino) return -1;
    for (i = 0; i < g_nctx && i < MAX_CTX; i++)
        if (g_imgs[i].real_ino == ino) return i;
    return -1;
}

static bool is_zygote_child(void)
{
    void *p = task_parent(current);
    if (!p) return false;
    return !strncmp(task_comm(p), "zygote", 6);
}

/* 作用域判定：整机模式放行所有进程，但 init 永远排除——
 * init 是属性区的写者，换了它的映射，setprop 就写进我们的匿名文件，
 * 真属性区不更新，persist.* 和系统服务都会出问题。
 * 用 init_task 指针比较（pid 1 对应的 task_struct 地址），避免依赖 pid 字段偏移。 */
static void *g_init_task;
static bool scope_match(void)
{
    if (!g_init_task) g_init_task = (void *)kallsyms_lookup_name("init_task");
    if (g_init_task && (void *)current == g_init_task) return false;
    if (g_scope_all) return true;
    return uid_target(current_uid());
}

// 已 mmap 过的进程换掉 VMA（备用路径，当前未启用）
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

// 每次 open 新建一个 shmem 镜像（ENABLE_FD_INJECT 路径）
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

// 每次 open 克隆一份独立镜像：struct file 的 f_pos 是共享的，
// 如果直接把同一份 img 换给多个进程，第一个 read() 读完后 f_pos 到 EOF，
// 后续 read() 会返回 0 字节（mmap 不受影响，所以只有"直接读文件"的进程会踩到）。
static struct file *clone_image(int idx)
{
    struct pimg *im = &g_imgs[idx];
    struct file *nf;
    void *buf;
    long long rpos = 0, wpos = 0;
    unsigned long sz = im->size;

    if (!sz || !im->img) return 0;   /* img 为空说明这一格还在初始化/已释放 */
    nf = p_shmem_file_setup(im->ctx, (long long)sz, 0);
    if (!nf || (unsigned long)nf >= (unsigned long)-4095) return 0;
    buf = p_vmalloc(sz);
    if (!buf) { p_fput(nf); return 0; }
    if (p_kernel_read(im->img, buf, sz, &rpos) != (long)sz ||
        p_kernel_write(nf, buf, sz, &wpos) != (long)sz) {
        p_vfree(buf);
        p_fput(nf);
        return 0;
    }
    p_vfree(buf);
    mark_inode_root(file_inode_(nf));
    return nf;
}

// openat 之后：把 fd 指向的“真实属性区文件”换成假镜像
void after_openat(hook_fargs4_t *args, void *udata)
{
    const char __user *fn;
    char path[192];
    int idx;
    long fd;
    struct file *nf;

    (void)udata;
    if (!g_ready || !p_replace_fd) return;

    fd = (long)args->ret;
    if (fd < 0) return;
    if (!scope_match()) return;

    fn = (const char __user *)syscall_argn(args, 1);
    if (compat_strncpy_from_user(path, fn, sizeof(path)) <= 0) return;
    path[sizeof(path) - 1] = 0;
    idx = match_ctx(path);
    if (g_scope_all) {
        /* 整机模式：每次都现读现改一份（不进缓存）。
         * 缓存模板是"加载那一刻"的快照，动态属性（sys.boot_completed、init.svc.*）
         * 会一直停在旧值；现读现改能保证新进程看到的是当前值。 */
        const char *base = path + sizeof(PROP_DIR) - 1;
        nf = 0;
        if (!strncmp(path, PROP_DIR, sizeof(PROP_DIR) - 1) &&
            strcmp(base, "properties_serial") && strcmp(base, "property_info"))
            nf = build_fresh(base);
    } else if (idx >= 0) {
        nf = clone_image(idx);                 /* 命预构建/已缓存模板 */
    } else {
        const char *base = path + sizeof(PROP_DIR) - 1;
        nf = 0;
        if (!strncmp(path, PROP_DIR, sizeof(PROP_DIR) - 1) &&
            strcmp(base, "properties_serial") && strcmp(base, "property_info")) {
            /* 未缓存：有空槽就顺手缓存（不淘汰任何已有项），满了才纯按需现造 */
            if (g_nctx < MAX_CTX && build_image(base) == 0) {
                idx = find_img(base);
                if (idx >= 0) nf = clone_image(idx);
            }
            if (!nf) nf = build_fresh(base);
        }
    }
    if (!nf) return;
    if (p_replace_fd((unsigned int)fd, nf, 0) < 0) {   // 成功则 fd 持有引用
        p_fput(nf);
        return;
    }
    if (!g_scope_all)   /* 整机模式下每个进程都会换，日志会刷屏 */
        pr_info("proparea: replaced fd %ld %s uid=%u\n", fd, path, current_uid());
}

// openat 之前：直接塞一个 fd 并跳过原调用（ENABLE_FD_INJECT 路径）
void before_openat(hook_fargs4_t *args, void *udata)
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
    if (!scope_match()) return;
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
    if (strstr(path, "/fd/")) { /* 调试用：命中读链接的 fd；默认静默，避免刷 dmesg */ }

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
                pr_info("proparea: readlink %s -> %s uid=%u\n", path, newp, current_uid());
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
