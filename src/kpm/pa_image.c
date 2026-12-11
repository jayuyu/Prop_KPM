// pa_image.c —— 属性区镜像构造
//
// 每个 ctx 读一份真实 /dev/__properties__/<ctx>，把字段改写后写进一个 shmem 文件，
// 之后目标进程 open 这个路径时用它顶替（见 pa_prop.c）。
#include "prop_area.h"

struct pimg g_imgs[MAX_CTX];
int g_nctx;
bool g_ready;

// prop_info 布局：serial(4) value[92] name[...]
// gen：serial>>24 是长度，bit16 是长属性标志，bit0 是“正在更新”
int patch_key(void *area, unsigned long sz, const char *key, const char *val)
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
        if (serial & (1u << 16)) continue;   // 长属性，值不在原位
        if (serial & 1) continue;            // 正在被 init 更新

        memset((char *)area + pi + 4, 0, VAL_LEN);
        memcpy((char *)area + pi + 4, val, vlen);
        serial = ((u32)vlen << 24) | ((serial + 2u) & 0x00FFFFFFu);
        memcpy((char *)area + pi, &serial, sizeof(serial));
        return 0;
    }
    return -1;
}

int find_img(const char *ctx)
{
    int i, n = g_nctx;
    if (n > MAX_CTX) n = MAX_CTX;
    for (i = 0; i < n; i++) {
        if (!__atomic_load_n(&g_imgs[i].ready, __ATOMIC_ACQUIRE)) continue;
        if (g_imgs[i].ctx[0] && !strcmp(g_imgs[i].ctx, ctx)) return i;
    }
    return -1;
}

int match_ctx(const char *path)
{
    const char *base;

    if (strncmp(path, PROP_DIR, sizeof(PROP_DIR) - 1) != 0) return -1;
    base = path + sizeof(PROP_DIR) - 1;
    if (!strcmp(base, "properties_serial") || !strcmp(base, "property_info")) return -1;
    return find_img(base);
}

// 核心：读真实区域 -> 打补丁 -> 写成 shmem
// quiet=1 时只用于按需构建，不逐条打日志（避免刷屏）
static struct file *make_image(const char *ctx, int quiet, unsigned long *sz_out,
                               struct file **real_out)
{
    char path[160];
    unsigned long sz = 0;
    void *raw;
    struct file *img;
    long long pos = 0;
    int i;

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
    for (i = 0; i < g_nkeys; i++) {
        size_t kl = strlen(g_keys[i]), vl = strlen(g_vals[i]);
        if (!kl || kl >= KEY_LEN || vl >= VAL_LEN) {
            if (!quiet) pr_err("proparea: skip %s (key/value too long)\n", g_keys[i]);
            continue;
        }
        if (patch_key(raw, sz, g_keys[i], g_vals[i]) == 0) {
            if (!quiet) pr_info("proparea: %s <= %s\n", g_keys[i], g_vals[i]);
        }
    }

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
    {
        long long zero = 0;
        p_kernel_write(img, raw, 0, &zero);   // kernel_write 会推进 f_pos，置回 0
    }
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
    return img;
}

// 预构建（配置里的 ctx，最多 MAX_CTX 个，作为模板快路径）
int build_image(const char *ctx)
{
    struct file *real = 0;
    unsigned long sz = 0;
    struct file *img;
    int idx;

    if (find_img(ctx) >= 0) return 0;

    /* 先原子占坑，再写 g_imgs[idx]：
     * 旧写法是"检查 g_nctx < MAX_CTX，然后写 g_imgs[g_nctx]"，
     * 两个线程同时走到这里时都会通过检查，后写的那个会写到 g_imgs[MAX_CTX] 越界，
     * 把紧跟在后面的全局变量（比如 orig_d_path 这个函数指针）覆盖成路径字符串。 */
    idx = __atomic_fetch_add(&g_nctx, 1, __ATOMIC_SEQ_CST);
    if (idx >= MAX_CTX) {
        pr_info("proparea: prewarm full, %s will build on demand\n", ctx);
        return -1;
    }

    img = make_image(ctx, 0, &sz, &real);
    if (!img) {
        pr_err("proparea: build %s failed\n", ctx);
        g_imgs[idx].ctx[0] = 0;      /* 留空坑，find_img 会跳过 */
        __atomic_store_n(&g_imgs[idx].ready, 0, __ATOMIC_RELEASE);
        return -1;
    }

    g_imgs[idx].img = img;
    g_imgs[idx].real = real;
    g_imgs[idx].real_ino = real ? file_inode_(real) : 0;
    g_imgs[idx].size = sz;
    memset(g_imgs[idx].ctx, 0, CTX_LEN);
    strncat(g_imgs[idx].ctx, ctx, CTX_LEN - 1);
    /* 所有字段写完再发布：否则别的线程可能看到 size 而 img 还是空 */
    __atomic_store_n(&g_imgs[idx].ready, 1, __ATOMIC_RELEASE);
    pr_info("proparea: prewarm[%d] ctx=%s size=%lu\n", idx, g_imgs[idx].ctx, sz);
    return 0;
}

// 按需构建：不进缓存，调用方 replace_fd 后由 fd 持有引用；不进任何数组
struct file *build_fresh(const char *ctx)
{
    unsigned long sz = 0;
    struct file *real = 0;
    struct file *img = make_image(ctx, 1, &sz, &real);
    if (real) p_filp_close(real, 0);
    if (img) pr_info("proparea: on-demand ctx=%s size=%lu\n", ctx, sz);
    return img;
}

// 从真实属性区读回某个 key 的当前值（Build sync 时当 from 用）
int read_key_real(const char *key, char *out, int outlen)
{
    int i;
    size_t klen = strlen(key);
    if (!klen || klen >= KEY_LEN || outlen < 2) return -1;
    for (i = 0; i < g_nctx; i++) {
        struct pimg *im = &g_imgs[i];
        void *buf;
        unsigned long off;
        long long pos = 0;
        if (!__atomic_load_n(&im->ready, __ATOMIC_ACQUIRE)) continue;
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
