// pa_prop.c —— 属性采集 hook
//
// 两条路径：
//   1) 整机模式：直接改真实属性区文件（tmpfs 共享页），zygote/所有进程立刻看到假值
//      —— 见 pa_image.c 的 patch_real_areas()
//   2) 单 App 模式：open("/dev/__properties__/...") 返回后 replace_fd 换成假镜像
//      （只影响之后 exec 的进程；App 从 zygote fork、继承映射，这条路径管不到）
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

    nf = img_acquire(base);
    if (!nf) return;
    if (p_replace_fd((unsigned int)fd, nf, 0) < 0) {   // 成功则 fd 持有引用
        p_fput(nf);
        return;
    }
}

// openat 之前：直接塞一个 fd 并跳过原调用（旧实验路径，默认关闭）
void before_openat(hook_fargs4_t *args, void *udata)
{
    const char __user *fn;
    char path[192];

    (void)udata;
    if (!g_ready || !ENABLE_FD_INJECT) return;

    fn = (const char __user *)syscall_argn(args, 1);
    if (compat_strncpy_from_user(path, fn, sizeof(path)) <= 0) return;
    path[sizeof(path) - 1] = 0;
    if (!scope_match()) return;
    if (strncmp(path, PROP_DIR, sizeof(PROP_DIR) - 1) != 0) return;
    pr_info("proparea: hit %s uid=%u (inject off)\n", path, current_uid());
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
