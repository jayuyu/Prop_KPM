// pa_image.c —— 属性区镜像构造与缓存
//
// 每个 ctx 只保留一份 shmem 镜像（所有进程的 fd 共享同一 struct file）。
// 早期实现是「每次 open 现造一份」，一个 getprop 子进程就会留下 8 份 128KB
// 的 shmem；整机模式跑几分钟就是几千份、几百 MB，最终 OOM panic
// （pstore: "System is deadlocked on memory"）。现在改成：
//   - 缓存命中且真实区没变 -> 直接复用，零拷贝
//   - 变了 / TTL 到期（动态属性）-> 重建一次，换指针，旧 file 只掉引用
//   - 槽满 / 建失败 -> 才退回按需现造
#include "prop_area.h"

struct pimg g_imgs[MAX_CTX];
int g_nctx;
bool g_ready;

/* 只用极短的临界区（取指针 + file 引用），临界区里绝不做可能睡眠的调用 */
static volatile int g_img_lock;
static volatile int g_refreshing;
static void img_lock(void)
{
    while (__atomic_exchange_n(&g_img_lock, 1, __ATOMIC_ACQUIRE)) { }
}
static void img_unlock(void) { __atomic_store_n(&g_img_lock, 0, __ATOMIC_RELEASE); }

/* fork() 的子进程可能在父进程持有 img_lock 时诞生（多线程 App 常见）：
 * 子进程里锁的持有线程不存在，任何属性区 open 会死锁。clone 钩子在子进程侧清锁。 */
void pa_img_reset_after_fork(void) { __atomic_store_n(&g_img_lock, 0, __ATOMIC_RELEASE); }

/* 动态属性 TTL：属性区 header 的 serial 在本机并不会随 setprop 变化（实测），
 * 所以再加一道时间兜底：缓存超过约 1 秒就重建一次。只有新进程会吃到新值 ——
 * 属性区一个进程只 mmap 一次，这是方案本身的天花板。 */
#define IMG_TTL_NS      1000000000ULL
#define IMG_TTL_JIFFIES 250UL          /* HZ=250 时约 1 秒 */
static unsigned long long now_tick(void)
{
    if (p_ktime_get_ns) return p_ktime_get_ns();
    if (p_jiffies) return (unsigned long long)__atomic_load_n(p_jiffies, __ATOMIC_RELAXED);
    return 0;
}
static int image_expired(unsigned long long stamp)
{
    unsigned long long now = now_tick();
    if (!now || !stamp) return 0;
    if (p_ktime_get_ns) return (now > stamp) && (now - stamp > IMG_TTL_NS);
    return (long)((unsigned long)now - (unsigned long)stamp) > (long)IMG_TTL_JIFFIES;
}

/* ---------------- key 首字节索引：patch 时先过滤再比对 ---------------- */

static short g_khead[256];
static short g_knext[MAX_KEYS];
static int g_keys_indexed;

void keys_index_init(void)
{
    int i;
    for (i = 0; i < 256; i++) g_khead[i] = -1;
    for (i = 0; i < MAX_KEYS; i++) g_knext[i] = -1;
    for (i = 0; i < g_nkeys; i++) {
        unsigned int c = (unsigned char)g_keys[i][0];
        g_knext[i] = g_khead[c];
        g_khead[c] = (short)i;
    }
    g_keys_indexed = 1;
}

/* 入口格式：prop_info = { u32 serial; char value[92]; char name[]; }
 * 头部 prop_area = { u32 bytes_used; u32 serial; u32 magic; u32 version; u32 reserved[28]; }（128B）
 * 条目从 128 开始，长度 96 + namelen + 1，4 字节对齐。 */
static int patch_entry(void *area, unsigned long sz, unsigned long pi,
                       const char *key, size_t klen, const char *val)
{
    char *name = (char *)area + pi + 96;
    u32 serial;
    size_t vlen = strlen(val);

    if (pi + 96 + klen + 1 > sz) return 0;
    if (memcmp(name, key, klen) != 0 || name[klen] != 0) return 0;
    memcpy(&serial, (char *)area + pi, sizeof(serial));
    if (serial & (1u << 16)) return 0;   // 长属性，值不在原位
    if (serial & 1) return 0;            // 正在被 init 更新
    memset((char *)area + pi + 4, 0, VAL_LEN);
    memcpy((char *)area + pi + 4, val, vlen);
    serial = ((u32)vlen << 24) | ((serial + 2u) & 0x00FFFFFFu);
    memcpy((char *)area + pi, &serial, sizeof(serial));
    return 1;
}

/* 顺序遍历条目，一次过完所有 key。返回命中的 key 数。 */
static int patch_area_walk(void *area, unsigned long sz, int *entries)
{
    unsigned long pi = 128, end;
    unsigned int used = 0;
    int hits = 0;

    *entries = 0;
    memcpy(&used, area, sizeof(used));
    end = 128UL + (unsigned long)used;
    if (used == 0 || end > sz || used < 4) end = sz;

    while (pi + 97 <= end) {
        char *name = (char *)area + pi + 96;
        unsigned int c;
        size_t maxn = (size_t)(end - (pi + 96));
        size_t nlen = 0;
        int i;

        while (nlen < maxn && nlen < 64 && name[nlen]) nlen++;
        if (nlen == 0 || nlen >= 64) break;    // 布局不对，交给兜底扫描
        (*entries)++;
        c = (unsigned char)name[0];
        for (i = g_khead[c]; i >= 0; i = g_knext[i]) {
            size_t klen = strlen(g_keys[i]);
            if (klen != nlen) continue;
            if (memcmp(name, g_keys[i], klen) != 0) continue;
            hits += patch_entry(area, sz, pi, g_keys[i], klen, g_vals[i]);
            break;
        }
        pi += (96 + nlen + 1 + 3) & ~3UL;
    }
    return hits;
}

/* 兜底：布局假设不成立时，按 4 字节步长扫 name 位置（老算法 + 首字节过滤） */
static int patch_area_scan(void *area, unsigned long sz)
{
    unsigned long pi;
    int hits = 0;

    for (pi = 0; pi + 96 + 1 <= sz; pi += 4) {
        char *name = (char *)area + pi + 96;
        unsigned int c = (unsigned char)name[0];
        int i;
        if (g_khead[c] < 0) continue;
        for (i = g_khead[c]; i >= 0; i = g_knext[i]) {
            size_t klen = strlen(g_keys[i]);
            if (pi + 96 + klen + 1 > sz) continue;
            hits += patch_entry(area, sz, pi, g_keys[i], klen, g_vals[i]);
        }
    }
    return hits;
}

static int patch_area(void *area, unsigned long sz, int *nkeys)
{
    int entries = 0;
    int hits;

    /* 索引没建（初始化早期）就不要扫：BSS 里的 head 全是 0 会成环 → 内核死循环 */
    if (!g_keys_indexed || !g_nkeys) {
        *nkeys = 0;
        return 0;
    }
    hits = patch_area_walk(area, sz, &entries);
    /* 顺序遍历一条都走不通，说明不是标准布局：退回 4 字节步长扫描 */
    if (entries == 0) hits = patch_area_scan(area, sz);
    *nkeys = hits;
    return hits;
}

int patch_key(void *area, unsigned long sz, const char *key, const char *val)
{
    size_t klen = strlen(key);
    unsigned long pi;

    if (!klen || klen >= KEY_LEN || strlen(val) >= VAL_LEN) return -1;
    for (pi = 0; pi + 96 + klen + 1 <= sz; pi += 4)
        if (patch_entry(area, sz, pi, key, klen, val)) return 0;
    return -1;
}

int find_img(const char *ctx)
{
    int i;
    for (i = 0; i < g_nctx && i < MAX_CTX; i++) {
        if (!__atomic_load_n(&g_imgs[i].ready, __ATOMIC_ACQUIRE)) continue;
        if (g_imgs[i].ctx[0] && !strcmp(g_imgs[i].ctx, ctx)) return i;
    }
    return -1;
}

/* 配置里所有 ctx 的假镜像是否都已就绪（避免在 reload 清空缓存的窗口里做 VMA 替换） */
int img_all_config_ready(void)
{
    int i, ok = 1;
    if (g_nctxnames <= 0) return 0;
    img_lock();
    for (i = 0; i < g_nctxnames && i < MAX_CTX; i++) {
        if (find_img(g_ctxs[i]) < 0) { ok = 0; break; }
    }
    img_unlock();
    return ok;
}

int match_ctx(const char *path)
{
    const char *base;
    if (strncmp(path, PROP_DIR, sizeof(PROP_DIR) - 1) != 0) return -1;
    base = path + sizeof(PROP_DIR) - 1;
    if (!strcmp(base, "properties_serial") || !strcmp(base, "property_info")) return -1;
    return find_img(base);
}

/* ---------------- 镜像构造 ---------------- */

static int read_hdr(struct file *f, unsigned int *used, unsigned int *serial)
{
    unsigned int h[2] = { 0, 0 };
    long long pos = 0;
    if (!f) return -1;
    if (p_kernel_read(f, h, sizeof(h), &pos) != (long)sizeof(h)) return -1;
    *used = h[0];
    *serial = h[1];
    return 0;
}

static struct file *make_image(const char *ctx, int quiet, unsigned long *sz_out,
                               struct file **real_out, unsigned int *used_out,
                               unsigned int *serial_out)
{
    char path[160];
    unsigned long sz = 0;
    void *raw;
    struct file *img;
    long long pos = 0;
    unsigned int used = 0, serial = 0;
    int nhit = 0;

    memset(path, 0, sizeof(path));
    strncat(path, PROP_DIR, sizeof(path) - 1);
    strncat(path, ctx, sizeof(path) - strlen(path) - 1);

    raw = read_all(path, &sz);
    if (!raw) return 0;
    if (sz < 4096 || *(u32 *)((char *)raw + 8) != PROP_AREA_MAGIC ||
        *(u32 *)((char *)raw + 12) != PROP_AREA_VERSION) {
        p_vfree(raw);
        return 0;
    }
    memcpy(&used, raw, sizeof(used));
    memcpy(&serial, (char *)raw + 4, sizeof(serial));
    patch_area(raw, sz, &nhit);

    img = p_shmem_file_setup(ctx, (long long)sz, 0);
    if (!img || (unsigned long)img >= (unsigned long)-4095) {
        p_vfree(raw);
        return 0;
    }
    if (p_kernel_write(img, raw, sz, &pos) != (long)sz) {
        p_fput(img);
        p_vfree(raw);
        return 0;
    }
    p_vfree(raw);
    mark_inode_root(file_inode_(img));

    if (real_out) {
        struct file *real = p_filp_open(path, K_O_RDONLY, 0);
        if (!real || (unsigned long)real >= (unsigned long)-4095) {
            p_fput(img);
            return 0;
        }
        *real_out = real;
    }
    *sz_out = sz;
    if (used_out) *used_out = used;
    if (serial_out) *serial_out = serial;
    if (!quiet)
        pr_info("proparea: image ctx=%s size=%lu patched=%d\n", ctx, sz, nhit);
    return img;
}

/* 预留一个槽：ctx 先写上、ready=0，其它线程的 find_img 会跳过它 */
static int claim_slot(const char *ctx)
{
    int i, idx = -1;

    img_lock();
    if (find_img(ctx) >= 0) {          /* 并发下别人已经建好了 */
        img_unlock();
        return -2;
    }
    for (i = 0; i < g_nctx && i < MAX_CTX; i++)
        if (!g_imgs[i].ready && !g_imgs[i].img) { idx = i; break; }
    if (idx < 0 && g_nctx < MAX_CTX) {
        idx = __atomic_fetch_add(&g_nctx, 1, __ATOMIC_SEQ_CST);
        if (idx >= MAX_CTX) { g_nctx = MAX_CTX; idx = -1; }
    }
    if (idx >= 0) {
        memset(g_imgs[idx].ctx, 0, CTX_LEN);
        strncat(g_imgs[idx].ctx, ctx, CTX_LEN - 1);
        g_imgs[idx].img = 0;
        g_imgs[idx].real = 0;
        g_imgs[idx].size = 0;
        __atomic_store_n(&g_imgs[idx].ready, 0, __ATOMIC_RELEASE);
    }
    img_unlock();
    return idx;
}

static void release_slot(int idx)
{
    if (idx < 0) return;
    img_lock();
    g_imgs[idx].ctx[0] = 0;
    __atomic_store_n(&g_imgs[idx].ready, 0, __ATOMIC_RELEASE);
    img_unlock();
}

static int fill_slot(int idx, const char *ctx)
{
    struct file *img, *real = 0;
    unsigned long sz = 0;
    unsigned int used = 0, serial = 0;

    img = make_image(ctx, 1, &sz, &real, &used, &serial);
    if (!img) {
        release_slot(idx);
        return -1;
    }
    img_lock();
    g_imgs[idx].img = img;
    g_imgs[idx].real = real;
    g_imgs[idx].real_ino = real ? file_inode_(real) : 0;
    g_imgs[idx].size = sz;
    g_imgs[idx].snap_used = used;
    g_imgs[idx].snap_serial = serial;
    g_imgs[idx].stamp = now_tick();
    __atomic_store_n(&g_imgs[idx].ready, 1, __ATOMIC_RELEASE);
    img_unlock();
    return 0;
}

/* 真实区变了 / TTL 到期：重建一次替换掉缓存
 * （旧 file 只掉缓存这一份引用；已有 fd/mmap 继续用旧页） */
static void refresh_slot(int idx)
{
    struct file *img, *real = 0, *old_img = 0, *old_real = 0;
    unsigned long sz = 0;
    unsigned int used = 0, serial = 0;
    char ctx[CTX_LEN];

    img_lock();
    if (idx < 0 || idx >= MAX_CTX || !g_imgs[idx].ctx[0]) { img_unlock(); return; }
    memset(ctx, 0, sizeof(ctx));
    strncat(ctx, g_imgs[idx].ctx, sizeof(ctx) - 1);
    img_unlock();

    /* 构建期间 ready 保持 1：读者继续拿旧镜像，不要出现「空窗期又建一份」；
     * 刷新走 quiet，否则每个 getprop 都会给 8 个区域各刷一行 dmesg */
    img = make_image(ctx, 1, &sz, &real, &used, &serial);

    img_lock();
    if (!img) {
        img_unlock();
        return;
    }
    if (strcmp(g_imgs[idx].ctx, ctx) != 0) {     /* 槽被复用，丢弃本次结果 */
        img_unlock();
        p_fput(img);
        if (real) p_filp_close(real, 0);
        return;
    }
    old_img = g_imgs[idx].img;
    old_real = g_imgs[idx].real;
    g_imgs[idx].img = img;
    g_imgs[idx].real = real;
    g_imgs[idx].real_ino = real ? file_inode_(real) : 0;
    g_imgs[idx].size = sz;
    g_imgs[idx].snap_used = used;
    g_imgs[idx].snap_serial = serial;
    g_imgs[idx].stamp = now_tick();
    __atomic_store_n(&g_imgs[idx].ready, 1, __ATOMIC_RELEASE);
    img_unlock();

    if (old_img) p_fput(old_img);
    if (old_real) p_filp_close(old_real, 0);
}

static struct file *img_ref(int idx)
{
    struct file *f = 0;
    img_lock();
    if (idx >= 0 && idx < MAX_CTX && __atomic_load_n(&g_imgs[idx].ready, __ATOMIC_ACQUIRE) &&
        g_imgs[idx].img) {
        f = g_imgs[idx].img;
        get_file_(f);
    }
    img_unlock();
    return f;
}

/* 返回已缓存槽的 file 引用（不触发构建）；给 VMA 替换用 */
struct file *img_ref_slot(int idx)
{
    return img_ref(idx);
}

/* 返回带引用的镜像 */
struct file *img_acquire(const char *ctx)
{
    int idx = find_img(ctx);
    struct file *f;

    if (idx >= 0) {
        struct file *real = 0;
        unsigned int used = 0, serial = 0, snap_used = 0, snap_serial = 0;
        unsigned long long stamp = 0;

        img_lock();
        if (idx < MAX_CTX && __atomic_load_n(&g_imgs[idx].ready, __ATOMIC_ACQUIRE) &&
            g_imgs[idx].real) {
            real = g_imgs[idx].real;
            snap_used = g_imgs[idx].snap_used;
            snap_serial = g_imgs[idx].snap_serial;
            stamp = g_imgs[idx].stamp;
            get_file_(real);
        }
        img_unlock();

        if (real) {
            int stale = 0;
            if (read_hdr(real, &used, &serial) == 0 &&
                (used != snap_used || serial != snap_serial))
                stale = 1;
            p_fput(real);
            if (!stale && image_expired(stamp)) stale = 1;
            if (stale) {
                int do_refresh = !__atomic_exchange_n(&g_refreshing, 1, __ATOMIC_ACQ_REL);
                if (do_refresh) {
                    refresh_slot(idx);
                    __atomic_store_n(&g_refreshing, 0, __ATOMIC_RELEASE);
                }
            }
        }
        f = img_ref(idx);
        if (f) return f;
        /* 刚好被并发的 reload 清掉：退到下面重新建 */
    }

    idx = claim_slot(ctx);
    if (idx == -2) {
        idx = find_img(ctx);
        if (idx >= 0) return img_ref(idx);
        return build_fresh(ctx);
    }
    if (idx < 0) return build_fresh(ctx);
    if (fill_slot(idx, ctx) < 0) return build_fresh(ctx);
    return img_ref(idx);
}

/* 预构建（配置里的 ctx）：返回 0 成功 */
int build_image(const char *ctx)
{
    int idx;

    if (find_img(ctx) >= 0) return 0;
    idx = claim_slot(ctx);
    if (idx == -2) return find_img(ctx) >= 0 ? 0 : -1;
    if (idx < 0) {
        pr_info("proparea: cache full, %s will build on demand\n", ctx);
        return -1;
    }
    if (fill_slot(idx, ctx) < 0) {
        pr_err("proparea: build %s failed\n", ctx);
        return -1;
    }
    return 0;
}

/* 按需构建：不进缓存，调用方 replace_fd 后由 fd 持有引用。
 * 注意不能走 img_acquire（它内部会回退调 build_fresh，会递归爆栈）。
 * 每 open 现造独立镜像（读真实区 + patch + 新 shmem），f_pos 互不影响。 */
struct file *build_fresh(const char *ctx)
{
    unsigned long sz = 0;
    struct file *real = 0;
    unsigned int used = 0, serial = 0;
    struct file *img = make_image(ctx, 1, &sz, &real, &used, &serial);
    if (real) p_filp_close(real, 0);
    return img;
}

/* reload：清空所有缓存槽。调用方（reload）之后会重新预构建配置里的 ctx。
 * 每个使用者都持有 file 引用，这里 fput 只是掉缓存这一份，不会影响已打开的 fd/mmap。 */
void free_images(void)
{
    struct file *imgs[MAX_CTX];
    struct file *reals[MAX_CTX];
    int i;

    img_lock();
    for (i = 0; i < MAX_CTX; i++) {
        imgs[i] = g_imgs[i].img;
        reals[i] = g_imgs[i].real;
        g_imgs[i].img = 0;
        g_imgs[i].real = 0;
        g_imgs[i].real_ino = 0;
        g_imgs[i].size = 0;
        g_imgs[i].snap_used = 0;
        g_imgs[i].snap_serial = 0;
        g_imgs[i].stamp = 0;
        g_imgs[i].ctx[0] = 0;
        __atomic_store_n(&g_imgs[i].ready, 0, __ATOMIC_RELEASE);
    }
    g_nctx = 0;
    img_unlock();

    for (i = 0; i < MAX_CTX; i++) {
        if (imgs[i]) p_fput(imgs[i]);
        if (reals[i]) p_filp_close(reals[i], 0);
    }
}

/* ---------------- 整机模式：直接改写真实属性区 ---------------- */
/* 属性区是 tmpfs 文件，所有进程（zygote/App/设置）都 mmap 同一份页。
 * 在 zygote 启动前把内容改掉，所有进程立刻看到假值，不需要 VMA/fork hook。
 * 只备份/还原「我们改过的 key」，绝不能整块回写——运行期间 init 还会改别的属性。 */
struct realkey { char key[KEY_LEN]; char val[VAL_LEN]; };
static struct realkey g_kbak[MAX_KEYS];
static int g_nkbak;

static struct realkey *kbak_find(const char *key)
{
    int i;
    for (i = 0; i < g_nkbak; i++)
        if (!strcmp(g_kbak[i].key, key)) return &g_kbak[i];
    return 0;
}

static void kbak_add(const char *key, const char *val)
{
    if (g_nkbak >= MAX_KEYS || kbak_find(key)) return;
    memset(&g_kbak[g_nkbak], 0, sizeof(g_kbak[0]));
    strncat(g_kbak[g_nkbak].key, key, KEY_LEN - 1);
    strncat(g_kbak[g_nkbak].val, val, VAL_LEN - 1);
    g_nkbak++;
}

/* 从属性区内存里读某个 key 的值（读不到返回 -1） */
static int area_get_key(void *area, unsigned long sz, const char *key, char *out, int outlen)
{
    size_t klen = strlen(key);
    unsigned long off;

    if (!klen || klen >= KEY_LEN) return -1;
    for (off = 96; off + klen + 1 <= sz; off += 4) {
        char *name = (char *)area + off;
        u32 serial;
        unsigned int vlen;
        if (memcmp(name, key, klen) != 0 || name[klen] != 0) continue;
        memcpy(&serial, (char *)area + off - 96, 4);
        if (serial & (1u << 16)) return -1;
        if (serial & 1) return -1;
        vlen = serial >> 24;
        if (vlen >= (unsigned int)outlen) vlen = (unsigned int)outlen - 1;
        memcpy(out, (char *)area + off - 92, vlen);
        out[vlen] = 0;
        return 0;
    }
    return -1;
}

static int real_path(const char *ctx, char *path, int len)
{
    memset(path, 0, len);
    strncat(path, PROP_DIR, len - 1);
    strncat(path, ctx, len - strlen(path) - 1);
    return (int)strlen(path);
}

int patch_real_areas(void)
{
    int i, ok = 0;

    for (i = 0; i < g_nctxnames && i < MAX_CTX; i++) {
        const char *ctx = g_ctxs[i];
        char path[160];
        struct file *f;
        void *raw, *work;
        unsigned long sz;
        long long pos = 0;
        int n = 0, k;

        real_path(ctx, path, sizeof(path));
        f = p_filp_open(path, 2 /* O_RDWR */, 0);
        if (!f || (unsigned long)f >= (unsigned long)-4095) {
            pr_err("proparea: open real %s failed\n", ctx);
            continue;
        }
        sz = inode_size(file_inode_(f));
        if (sz < 4096 || sz > (4u << 20)) {
            p_filp_close(f, 0);
            continue;
        }
        raw = p_vmalloc(sz);
        work = p_vmalloc(sz);
        if (!raw || !work) {
            if (raw) p_vfree(raw);
            if (work) p_vfree(work);
            p_filp_close(f, 0);
            continue;
        }
        if (p_kernel_read(f, raw, sz, &pos) != (long)sz) {
            p_vfree(raw);
            p_vfree(work);
            p_filp_close(f, 0);
            continue;
        }

        /* 第一次改到某个 key：先记下它此刻的真值 */
        for (k = 0; k < g_nkeys; k++) {
            char orig[VAL_LEN];
            if (kbak_find(g_keys[k])) continue;
            if (area_get_key(raw, sz, g_keys[k], orig, sizeof(orig)) == 0)
                kbak_add(g_keys[k], orig);
        }

        memcpy(work, raw, sz);
        patch_area(work, sz, &n);
        pos = 0;
        if (p_kernel_write(f, work, sz, &pos) != (long)sz)
            pr_err("proparea: write real %s failed\n", ctx);
        else {
            ok++;
            pr_info("proparea: real %s patched=%d\n", ctx, n);
        }
        p_vfree(raw);
        p_vfree(work);
        p_filp_close(f, 0);
    }
    return ok;
}

void restore_real_areas(void)
{
    int i, k;

    for (i = 0; i < g_nctxnames && i < MAX_CTX; i++) {
        const char *ctx = g_ctxs[i];
        char path[160];
        struct file *f;
        void *raw, *work;
        unsigned long sz;
        long long pos = 0;

        real_path(ctx, path, sizeof(path));
        f = p_filp_open(path, 2 /* O_RDWR */, 0);
        if (!f || (unsigned long)f >= (unsigned long)-4095) continue;
        sz = inode_size(file_inode_(f));
        if (sz < 4096 || sz > (4u << 20)) { p_filp_close(f, 0); continue; }
        raw = p_vmalloc(sz);
        work = p_vmalloc(sz);
        if (!raw || !work) {
            if (raw) p_vfree(raw);
            if (work) p_vfree(work);
            p_filp_close(f, 0);
            continue;
        }
        if (p_kernel_read(f, raw, sz, &pos) == (long)sz) {
            memcpy(work, raw, sz);
            for (k = 0; k < g_nkbak; k++)
                patch_key(work, sz, g_kbak[k].key, g_kbak[k].val);
            pos = 0;
            p_kernel_write(f, work, sz, &pos);
        }
        p_vfree(raw);
        p_vfree(work);
        p_filp_close(f, 0);
    }
    if (g_nkbak) pr_info("proparea: restored %d key(s)\n", g_nkbak);
    g_nkbak = 0;
}

/* 从真实属性区读回某个 key 的当前值（Build sync 时当 from 用） */
int read_key_real(const char *key, char *out, int outlen)
{
    int i;
    size_t klen = strlen(key);
    if (!klen || klen >= KEY_LEN || outlen < 2) return -1;
    for (i = 0; i < g_nctx && i < MAX_CTX; i++) {
        struct pimg *im = &g_imgs[i];
        struct file *real = 0;
        unsigned long sz;
        void *buf;
        unsigned long off;
        long long pos = 0;

        img_lock();
        if (__atomic_load_n(&im->ready, __ATOMIC_ACQUIRE) && im->real && im->size >= 4096) {
            real = im->real;
            sz = im->size;
            get_file_(real);
        }
        img_unlock();
        if (!real) continue;

        buf = p_vmalloc(sz);
        if (!buf) { p_fput(real); continue; }
        if (p_kernel_read(real, buf, sz, &pos) != (long)sz) {
            p_vfree(buf);
            p_fput(real);
            continue;
        }
        p_fput(real);
        for (off = 96; off + klen + 1 <= sz; off += 4) {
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
