// pa_build.c —— Build 字段改写（改的是 ART 进程内存，不是属性区）
//
// String 对象块：[klass 4B][monitor 4B][length 4B][pad 4B][LATIN1 数据]
// length = 字符数 × 2；Build 的静态字段槽里存的是这个块的地址。
#include "prop_area.h"

struct build_ent g_build[MAX_BUILD];
int g_nbuild;
unsigned long g_slot_base;   /* Build 类静态区锚点（MODEL 字段槽） */
unsigned long g_slot_ver;    /* Build.VERSION 类静态区锚点（SECURITY_PATCH 槽） */

/* 已经当作 scratch 用过的 String 对象地址；find_scratch 必须跳过它们，
 * 否则后面 retarget 的字段会拿到同一个对象，互相覆盖内容。 */
#define MAX_SCRATCH 64
static unsigned long g_scratch_used[MAX_SCRATCH];
static int g_nscratch;

static unsigned long alloc_scratch(struct task_struct *t, unsigned int klass, int need)
{
    unsigned long s = 0;
    int i;
    for (i = g_nranges - 1; i >= 0 && !s; i--)
        s = find_scratch(t, g_ranges[i][0], g_ranges[i][1], klass, need,
                         g_scratch_used, g_nscratch);
    if (s && g_nscratch < MAX_SCRATCH) g_scratch_used[g_nscratch++] = s;
    return s;
}

/* ---- 动态字段布局 ----
 * 设备上的 app_process 反射工具（tools/layout）生成 /data/adb/kp-next/build_layout.conf：
 *   FIELD <Build|VERSION> <字段名> <ref|long|int|short|bool> <相对静态存储基址的偏移>
 * 偏移由 ART 静态字段布局规则算出（引用字段 → 8 字节对齐的 long → int → short → bool，
 * 组内按 dex 字段名字典序），跨 Android 版本只需在设备上重新生成。 */
struct lfield { char name[40]; unsigned char kind; int off; };   /* 0=ref 1=long 2=int 3=short 4=bool */
static struct lfield g_lay_b[96], g_lay_v[96];
static int g_nlay_b, g_nlay_v;
static int g_lay_b_model = -1, g_lay_v_sec = -1;

static int layout_find(int ver, const char *name, int *off, int *kind)
{
    struct lfield *arr = ver ? g_lay_v : g_lay_b;
    int n = ver ? g_nlay_v : g_nlay_b, i;
    for (i = 0; i < n; i++) {
        if (strcmp(arr[i].name, name) == 0) {
            *off = arr[i].off;
            *kind = (int)arr[i].kind;
            return 1;
        }
    }
    return 0;
}

/* ---- 动态属性↔字段映射 ----
 * /data/adb/kp-next/build_fields.map（可由模块资产/控制台更新，无需重编 KPM）：
 *   MAP <属性> <Build字段> [raw|bool|first|second|eq:<值>|codename_active]
 *   ANCHOR <Build|VERSION> <用于定位该静态区槽位的属性>
 * 未提供该文件时回退到下面内置的 Android 标准映射。 */
#define MAX_MAP2 160
struct map2ent { char prop[64]; char field[40]; char tr[24]; };
static struct map2ent g_map2[MAX_MAP2];
static int g_nmap2;
static char g_anchor_b_prop[64] = "ro.product.model";
static char g_anchor_v_prop[64] = "ro.build.version.security_patch";
static char g_anchor_b_field[40] = "MODEL";
static char g_anchor_v_field[40] = "SECURITY_PATCH";

static void map_transform(const char *tr, const char *val, char *out, int outsz)
{
    out[0] = 0;
    if (!tr || !tr[0] || !strcmp(tr, "raw")) {
        strncat(out, val, (size_t)outsz - 1);
        return;
    }
    if (!strcmp(tr, "bool")) {
        out[0] = (val[0] == '1' || !strncmp(val, "true", 4) || !strncmp(val, "yes", 3)) ? '1' : '0';
        out[1] = 0;
        return;
    }
    if (!strcmp(tr, "first") || !strcmp(tr, "second")) {
        const char *p = val, *q;
        int l;
        while (*p == ' ') p++;
        if (!strcmp(tr, "second")) {
            q = p;
            while (*q && *q != ',') q++;
            if (!*q) return;
            q++;
            while (*q == ' ') q++;
            p = q;
        }
        q = p;
        while (*q && *q != ',') q++;
        l = (int)(q - p);
        if (l > outsz - 1) l = outsz - 1;
        memcpy(out, p, (size_t)l);
        out[l] = 0;
        return;
    }
    if (!strncmp(tr, "eq:", 3)) {
        out[0] = !strcmp(val, tr + 3) ? '1' : '0';
        out[1] = 0;
        return;
    }
    if (!strcmp(tr, "codename_active")) {
        if (!strncmp(val, "REL", 3) && (val[3] == 0 || val[3] == ',')) return;
        strncat(out, val, (size_t)outsz - 1);
        return;
    }
    strncat(out, val, (size_t)outsz - 1);
}

static void build_map_load(void)
{
    unsigned long sz = 0;
    char *buf, *line;
    size_t pos = 0;

    g_nmap2 = 0;
    strncpy(g_anchor_b_prop, "ro.product.model", sizeof(g_anchor_b_prop) - 1);
    strncpy(g_anchor_v_prop, "ro.build.version.security_patch", sizeof(g_anchor_v_prop) - 1);
    strncpy(g_anchor_b_field, "MODEL", sizeof(g_anchor_b_field) - 1);
    strncpy(g_anchor_v_field, "SECURITY_PATCH", sizeof(g_anchor_v_field) - 1);
    buf = read_all("/data/adb/kp-next/build_fields.map", &sz);
    if (!buf) {
        pr_info("proparea: no build_fields.map, using built-in mapping\n");
        return;
    }
    while (pos < sz) {
        char *nl = memchr(buf + pos, '\n', sz - pos);
        char *tok[6];
        int nt = 0;
        char *p;
        if (nl) *nl = 0;
        line = buf + pos;
        trim(line);
        if (line[0] && line[0] != '#') {
            p = line;
            while (*p && nt < 6) {
                while (*p == ' ' || *p == '\t') p++;
                if (!*p) break;
                tok[nt++] = p;
                while (*p && *p != ' ' && *p != '\t') p++;
                if (*p) *p++ = 0;
            }
            if (nt >= 3 && !strcmp(tok[0], "MAP") && g_nmap2 < MAX_MAP2) {
                struct map2ent *e = &g_map2[g_nmap2++];
                memset(e, 0, sizeof(*e));
                strncat(e->prop, tok[1], sizeof(e->prop) - 1);
                strncat(e->field, tok[2], sizeof(e->field) - 1);
                strncat(e->tr, (nt >= 4) ? tok[3] : "raw", sizeof(e->tr) - 1);
            } else if (nt >= 3 && !strcmp(tok[0], "ANCHOR")) {
                /* ANCHOR <Build|VERSION> <字段> <属性>；也兼容旧写法 ANCHOR <class> <属性> */
                const char *cls = tok[1];
                const char *fld = (nt >= 4) ? tok[2] : 0;
                const char *prp = (nt >= 4) ? tok[3] : tok[2];
                if (!strcmp(cls, "Build")) {
                    strncpy(g_anchor_b_prop, prp, sizeof(g_anchor_b_prop) - 1);
                    if (fld) strncpy(g_anchor_b_field, fld, sizeof(g_anchor_b_field) - 1);
                } else if (!strcmp(cls, "VERSION")) {
                    strncpy(g_anchor_v_prop, prp, sizeof(g_anchor_v_prop) - 1);
                    if (fld) strncpy(g_anchor_v_field, fld, sizeof(g_anchor_v_field) - 1);
                }
            }
        }
        if (!nl) break;
        pos = (size_t)(nl - buf) + 1;
    }
    p_vfree(buf);
    pr_info("proparea: map loaded entries=%d anchor_b=%s anchor_v=%s\n",
            g_nmap2, g_anchor_b_prop, g_anchor_v_prop);
}

void build_layout_load(void)
{
    unsigned long sz = 0;
    char *buf, *line;
    size_t pos = 0;

    g_nlay_b = g_nlay_v = 0;
    g_lay_b_model = g_lay_v_sec = -1;
    buf = read_all("/data/adb/kp-next/build_layout.conf", &sz);
    if (!buf) {
        pr_info("proparea: no build_layout.conf, using built-in Android 13 tables\n");
        return;
    }
    while (pos < sz) {
        char *nl = memchr(buf + pos, '\n', sz - pos);
        char *tok[6];
        int nt = 0;
        char *p;
        if (nl) *nl = 0;
        line = buf + pos;
        trim(line);
        if (!strncmp(line, "FIELD ", 6)) {
            p = line + 6;
            while (nt < 6) {
                while (*p == ' ') p++;
                if (!*p) break;
                tok[nt++] = p;
                while (*p && *p != ' ') p++;
                if (*p) *p++ = 0;
            }
            if (nt >= 4) {
                struct lfield *arr = 0;
                int *cnt = 0;
                if (!strcmp(tok[0], "Build")) { arr = g_lay_b; cnt = &g_nlay_b; }
                else if (!strcmp(tok[0], "VERSION")) { arr = g_lay_v; cnt = &g_nlay_v; }
                if (arr && *cnt < 96) {
                    unsigned long offu = 0;
                    struct lfield *e = &arr[(*cnt)++];
                    parse_uint(tok[3], &offu);
                    memset(e, 0, sizeof(*e));
                    strncat(e->name, tok[1], sizeof(e->name) - 1);
                    if (!strcmp(tok[2], "long")) e->kind = 1;
                    else if (!strcmp(tok[2], "int")) e->kind = 2;
                    else if (!strcmp(tok[2], "short")) e->kind = 3;
                    else if (!strcmp(tok[2], "bool")) e->kind = 4;
                    else e->kind = 0;
                    e->off = (int)offu;
                    if (arr == g_lay_b && !strcmp(tok[1], "MODEL")) g_lay_b_model = e->off;
                    if (arr == g_lay_v && !strcmp(tok[1], "SECURITY_PATCH")) g_lay_v_sec = e->off;
                }
            }
        }
        if (!nl) break;
        pos = (size_t)(nl - buf) + 1;
    }
    p_vfree(buf);
    pr_info("proparea: layout loaded build=%d(model@%d) version=%d(sec@%d)\n",
            g_nlay_b, g_lay_b_model, g_nlay_v, g_lay_v_sec);
    build_map_load();
    {
        int ao = 0, ak = 0;
        if (layout_find(0, g_anchor_b_field, &ao, &ak)) g_lay_b_model = ao;
        if (layout_find(1, g_anchor_v_field, &ao, &ak)) g_lay_v_sec = ao;
        pr_info("proparea: anchors build=%s@%d(prop=%s) version=%s@%d(prop=%s)\n",
                g_anchor_b_field, g_lay_b_model, g_anchor_b_prop,
                g_anchor_v_field, g_lay_v_sec, g_anchor_v_prop);
    }
}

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
    {"ro.bootloader", "BOOTLOADER"},
    {"gsm.version.baseband", "RADIO"},
    {"ro.boot.hardware.sku", "SKU"},
    {"ro.boot.product.hardware.sku", "ODM_SKU"},
    {"ro.serialno", "SERIAL"},
    {"ro.soc.model", "SOC_MODEL"},
    {"ro.soc.manufacturer", "SOC_MANUFACTURER"},
    {"ro.product.cpu.abilist", "SUPPORTED_ABIS"},
    {"ro.product.cpu.abilist32", "SUPPORTED_32_BIT_ABIS"},
    {"ro.product.cpu.abilist64", "SUPPORTED_64_BIT_ABIS"},
    {"ro.product.cpu.abilist64", "CPU_ABI"},
    {"ro.product.cpu.abilist64", "CPU_ABI2"},
    {"ro.build.version.release", "VERSION.RELEASE"},
    {"ro.build.version.incremental", "VERSION.INCREMENTAL"},
    {"ro.build.version.codename", "VERSION.CODENAME"},
    {"ro.build.version.base_os", "VERSION.BASE_OS"},
    {"ro.build.version.release_or_codename", "VERSION.RELEASE_OR_CODENAME"},
    {"ro.build.version.release_or_preview_display", "VERSION.RELEASE_OR_PREVIEW_DISPLAY"},
    {"ro.build.version.preview_sdk_fingerprint", "VERSION.PREVIEW_SDK_FINGERPRINT"},
    {"ro.build.version.sdk", "VERSION.SDK"},
    {"ro.build.version.sdk", "VERSION.SDK_INT"},
    {"ro.build.version.security_patch", "VERSION.SECURITY_PATCH"},
    {"ro.build.version.all_codenames", "VERSION.ALL_CODENAMES"},
    {"ro.build.version.known_codenames", "VERSION.KNOWN_CODENAMES"},
    {"ro.product.first_api_level", "VERSION.DEVICE_INITIAL_SDK_INT"},
    {"ro.media_performance_class", "VERSION.MEDIA_PERFORMANCE_CLASS"},
    {"ro.build.version.min_supported_target_sdk", "VERSION.MIN_SUPPORTED_TARGET_SDK_INT"},
    {"ro.build.version.preview_sdk", "VERSION.PREVIEW_SDK_INT"},
    {"ro.hw_timeout_multiplier", "HW_TIMEOUT_MULTIPLIER"},
    {"ro.treble.enabled", "IS_TREBLE_ENABLED"},
    {"ro.debuggable", "IS_DEBUGGABLE"},
    {"ro.boot.qemu", "IS_EMULATOR"},
    {"ro.boot.container", "IS_ARC"},
    {"ro.build.date.utc", "TIME"},
};
#define NBMAP ((int)(sizeof(g_bmap) / sizeof(g_bmap[0])))

const char *field_to_prop(const char *f)
{
    int i;
    if (g_nmap2 > 0) {
        for (i = 0; i < g_nmap2; i++)
            if (!strcmp(g_map2[i].field, f)) return g_map2[i].prop;
        return 0;
    }
    for (i = 0; i < NBMAP; i++)
        if (!strcmp(g_bmap[i].field, f)) return g_bmap[i].prop;
    return 0;
}

const char *prop_to_field(const char *p)
{
    int i;
    if (g_nmap2 > 0) {
        for (i = 0; i < g_nmap2; i++)
            if (!strcmp(g_map2[i].prop, p)) return g_map2[i].field;
        return 0;
    }
    for (i = 0; i < NBMAP; i++)
        if (!strcmp(g_bmap[i].prop, p)) return g_bmap[i].field;
    return 0;
}

/* 跳过 dalvik region space：那里放的是运行期新建的 String（App 自己读属性后拷的副本），
 * Build 的静态字符串在 boot/app image 区，先命中 region space 会找错槽。 */
static int range_skip(unsigned long s, unsigned long e)
{
    return (s == 0x12c00000UL && e == 0x32c00000UL);
}
// 找到某个属性的真值对应的 String 对象，再找"指向它的字段槽"
// 用途：给 Build / Build.VERSION 两个类的静态区各定一个锚点，
//       后面所有短值（"13" / "REL" / "Google"）只在锚点附近找槽，
//       避免把同名的 interned 串改到别的类里去。
static unsigned long anchor_for(struct task_struct *t, const char *prop)
{
    char real[VAL_LEN];
    unsigned long hit = 0, block, slot = 0;
    int found = 0, i, len;

    if (read_key_real(prop, real, sizeof(real)) != 0 || !real[0]) return 0;
    len = (int)strlen(real);
    if (len < 4) return 0;

    for (i = 0; i < g_nranges && !found; i++) {
        if (range_skip(g_ranges[i][0], g_ranges[i][1])) continue;
        hit = find_string_in(t, g_ranges[i][0], g_ranges[i][1], real, len, &found);
    }
    if (!found) return 0;
    block = hit - 16;

    found = 0;   /* 上一轮搜字符串时 found=1，复用会让指针搜索循环直接跳过 */
    for (i = 0; i < g_nranges && !found; i++) {
        if (range_skip(g_ranges[i][0], g_ranges[i][1])) continue;
        slot = find_ptr_in(t, g_ranges[i][0], g_ranges[i][1],
                           (unsigned int)block, g_ranges[i][1], &found);
    }
    if (!found) {
        found = 0;
        slot = find_ptr_in(t, 0x6f000000UL, 0x76000000UL,
                           (unsigned int)block, 0x76000000UL, &found);
    }
    return found ? slot : 0;
}

static int g_anchor_pid;   /* 锚点属于哪个 pid，换进程就重算 */

void build_reset(void)
{
    g_slot_base = 0;
    g_slot_ver = 0;
    g_anchor_pid = 0;
    g_nscratch = 0;
}

int build_anchor(struct task_struct *t)
{
    /* 同一个进程内锚点不会变：已经算过就直接复用。
     * 不能每次都重算——值被改过之后，真值在内存里已经搜不到了。 */
    if (g_anchor_pid == g_scan_pid && (g_slot_base || g_slot_ver)) return 1;

    g_nscratch = 0;   /* 换了进程：之前占用的 scratch 地址表清零 */
    g_slot_base = anchor_for(t, g_anchor_b_prop);
    g_slot_ver = anchor_for(t, g_anchor_v_prop);
    g_anchor_pid = g_scan_pid;
    pr_info("proparea: anchor build=%lx version=%lx pid=%d\n",
            g_slot_base, g_slot_ver, g_scan_pid);
    return (g_slot_base || g_slot_ver) ? 1 : 0;
}

static int is_version_field(const char *n)
{
    return !strncmp(n, "VERSION.", 8);
}

/* Build / Build.VERSION 的静态引用字段，按 dex field 名的字典序排列（ART 静态区按此序
 * 连续存放 4 字节引用槽）。锚点是 MODEL / SECURITY_PATCH 的槽，其余字段的槽位可用
 * 固定偏移算出来 —— 不再靠"找指向某字符串的槽"猜，共享串（device/product/board/
 * hardware 都为 "oriole"）也能精确改到自己的槽。 */
static const char *g_build_fields[] = {
    "BOARD", "BOOTLOADER", "BRAND", "CPU_ABI", "CPU_ABI2", "DEVICE", "DISPLAY",
    "FINGERPRINT", "HARDWARE", "HOST", "ID", "MANUFACTURER", "MODEL", "ODM_SKU",
    "PRODUCT", "RADIO", "SERIAL", "SKU", "SOC_MANUFACTURER", "SOC_MODEL",
    "SUPPORTED_32_BIT_ABIS", "SUPPORTED_64_BIT_ABIS", "SUPPORTED_ABIS", "TAG",
    "TAGS", "TYPE", "UNKNOWN", "USER"
};
#define BUILD_MODEL_IDX 12
static const char *g_version_fields[] = {
    "ACTIVE_CODENAMES", "ALL_CODENAMES", "BASE_OS", "CODENAME", "INCREMENTAL",
    "KNOWN_CODENAMES", "PREVIEW_SDK_FINGERPRINT", "RELEASE", "RELEASE_OR_CODENAME",
    "RELEASE_OR_PREVIEW_DISPLAY", "SDK", "SECURITY_PATCH"
};
#define VERSION_SECPATCH_IDX 11

/* 字段名 -> 静态槽地址；有 build_layout.conf 时按运行时布局算，否则回退内置表 */
static int build_field_slot_name(const char *name, unsigned long *slot_out)
{
    int i, n;
    unsigned long base;
    int idx;
    int loff, lkind;

    if (!strncmp(name, "VERSION.", 8)) {
        if (g_nlay_v > 0 && g_lay_v_sec >= 0 && g_slot_ver &&
            layout_find(1, name + 8, &loff, &lkind) && lkind == 0) {
            *slot_out = g_slot_ver + (unsigned long)(loff - g_lay_v_sec);
            return 1;
        }
        base = g_slot_ver;
        idx = VERSION_SECPATCH_IDX;
        n = (int)(sizeof(g_version_fields) / sizeof(g_version_fields[0]));
        if (!base) return 0;
        for (i = 0; i < n; i++) {
            if (!strcmp(g_version_fields[i], name + 8)) {
                *slot_out = base + (unsigned long)((long)(i - idx) * 4L);
                return 1;
            }
        }
        return 0;
    }
    if (g_nlay_b > 0 && g_lay_b_model >= 0 && g_slot_base &&
        layout_find(0, name, &loff, &lkind) && lkind == 0) {
        *slot_out = g_slot_base + (unsigned long)(loff - g_lay_b_model);
        return 1;
    }
    base = g_slot_base;
    idx = BUILD_MODEL_IDX;
    n = (int)(sizeof(g_build_fields) / sizeof(g_build_fields[0]));
    if (!base) return 0;
    for (i = 0; i < n; i++) {
        if (!strcmp(g_build_fields[i], name)) {
            *slot_out = base + (unsigned long)((long)(i - idx) * 4L);
            return 1;
        }
    }
    return 0;
}

static int build_field_slot(struct build_ent *be, unsigned long *slot_out)
{
    return build_field_slot_name(be->name, slot_out);
}

/* 数一数已知的 Build / VERSION 静态槽里有多少个指向同一个 String 对象 */
static int build_slot_refs(struct task_struct *t, unsigned int block)
{
    int i, refs = 0;
    if (g_nlay_b > 0 && g_slot_base && g_lay_b_model >= 0) {
        for (i = 0; i < g_nlay_b; i++)
            if (g_lay_b[i].kind == 0 &&
                rd32(t, g_slot_base + (unsigned long)(g_lay_b[i].off - g_lay_b_model)) == block)
                refs++;
    } else if (g_slot_base) {
        int nb = (int)(sizeof(g_build_fields) / sizeof(g_build_fields[0]));
        for (i = 0; i < nb; i++)
            if (rd32(t, g_slot_base + (unsigned long)((long)(i - BUILD_MODEL_IDX) * 4L)) == block)
                refs++;
    }
    if (g_nlay_v > 0 && g_slot_ver && g_lay_v_sec >= 0) {
        for (i = 0; i < g_nlay_v; i++)
            if (g_lay_v[i].kind == 0 &&
                rd32(t, g_slot_ver + (unsigned long)(g_lay_v[i].off - g_lay_v_sec)) == block)
                refs++;
    } else if (g_slot_ver) {
        int nv = (int)(sizeof(g_version_fields) / sizeof(g_version_fields[0]));
        for (i = 0; i < nv; i++)
            if (rd32(t, g_slot_ver + (unsigned long)((long)(i - VERSION_SECPATCH_IDX) * 4L)) == block)
                refs++;
    }
    return refs;
}

/* 一个 String 对象的可用数据容量（沿用原逻辑：往后找下一个同 klass 的对象起始） */
static unsigned long build_cap(struct task_struct *t, unsigned long block, unsigned int klass)
{
    unsigned long a, nb = 0;
    for (a = block + 16; a < block + 0x800; a += 8) {
        if (rd32(t, a) == klass) { nb = a; break; }
    }
    return (nb > block + 16) ? nb - (block + 16) : 0;
}

/* ---- 整型/长整型/布尔字段：偏移相对各自锚点 ---- */
enum { BT_INT = 1, BT_LONG = 2, BT_BOOL = 3 };
static const struct bprim { const char *name; int off; int kind; } g_build_prims[] = {
    {"TIME", 64, BT_LONG},
    {"HW_TIMEOUT_MULTIPLIER", 72, BT_INT},
    {"IS_ARC", 76, BT_BOOL},
    {"IS_DEBUGGABLE", 77, BT_BOOL},
    {"IS_EMULATOR", 78, BT_BOOL},
    {"IS_ENG", 79, BT_BOOL},
    {"IS_TREBLE_ENABLED", 80, BT_BOOL},
    {"IS_USER", 81, BT_BOOL},
    {"IS_USERDEBUG", 82, BT_BOOL},
    {"PERMISSIONS_REVIEW_REQUIRED", 83, BT_BOOL},
};
static const struct bprim g_version_prims[] = {
    {"VERSION.DEVICE_INITIAL_SDK_INT", 4, BT_INT},
    {"VERSION.MEDIA_PERFORMANCE_CLASS", 8, BT_INT},
    {"VERSION.MIN_SUPPORTED_TARGET_SDK_INT", 12, BT_INT},
    {"VERSION.PREVIEW_SDK_INT", 16, BT_INT},
    {"VERSION.RESOURCES_SDK_INT", 20, BT_INT},
    {"VERSION.SDK_INT", 24, BT_INT},
};

static int prim_lookup(const char *name, int *off, int *kind)
{
    int i, n;
    int ver = 0, loff = 0, lkind = 0, baseoff;
    const char *nname = name;

    if (!strncmp(name, "VERSION.", 8)) { ver = 1; nname = name + 8; }
    if (ver ? (g_nlay_v > 0 && g_lay_v_sec >= 0 && layout_find(1, nname, &loff, &lkind))
            : (g_nlay_b > 0 && g_lay_b_model >= 0 && layout_find(0, nname, &loff, &lkind))) {
        baseoff = ver ? g_lay_v_sec : g_lay_b_model;
        if (lkind == 2) { *off = loff - baseoff; *kind = BT_INT; return 1; }
        if (lkind == 1) { *off = loff - baseoff; *kind = BT_LONG; return 1; }
        if (lkind == 4) { *off = loff - baseoff; *kind = BT_BOOL; return 1; }
        return 0;   /* ref 字段不归 prim 处理 */
    }
    n = (int)(sizeof(g_build_prims) / sizeof(g_build_prims[0]));
    for (i = 0; i < n; i++)
        if (!strcmp(g_build_prims[i].name, name)) {
            *off = g_build_prims[i].off; *kind = g_build_prims[i].kind; return 1;
        }
    n = (int)(sizeof(g_version_prims) / sizeof(g_version_prims[0]));
    for (i = 0; i < n; i++)
        if (!strcmp(g_version_prims[i].name, name)) {
            *off = g_version_prims[i].off; *kind = g_version_prims[i].kind; return 1;
        }
    return 0;
}

static unsigned long long b_parse_u64(const char *s)
{
    unsigned long long v = 0;
    int base = 10;
    while (*s == ' ') s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
    for (;; s++) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (base == 16 && ((*s | 32) >= 'a' && (*s | 32) <= 'f')) d = (*s | 32) - 'a' + 10;
        else break;
        if (d >= base) break;
        v = v * (unsigned long long)base + (unsigned long long)d;
    }
    return v;
}

static int apply_prim(struct task_struct *t, struct build_ent *be, int off, int kind)
{
    unsigned long base = (!strncmp(be->name, "VERSION.", 8)) ? g_slot_ver : g_slot_base;
    unsigned long addr;

    if (!base) return 0;
    addr = base + (unsigned long)off;
    if (kind == BT_BOOL) {
        unsigned char b = (be->to[0] == '1' || !strncmp(be->to, "true", 4) ||
                           !strncmp(be->to, "yes", 3)) ? 1 : 0;
        unsigned char cur = 0;
        if (p_access_process_vm(t, addr, &cur, 1, 0x8) == 1 && cur == b) return 1;
        if (p_access_process_vm(t, addr, &b, 1, 0x9) != 1) return 0;
        pr_info("proparea: build %s bool @%lx = %u\n", be->name, addr, b);
        return 1;
    } else if (kind == BT_INT) {
        unsigned int v = (unsigned int)b_parse_u64(be->to);
        unsigned int cur = 0;
        if (p_access_process_vm(t, addr, &cur, 4, 0x8) == 4 && cur == v) return 1;
        if (p_access_process_vm(t, addr, &v, 4, 0x9) != 4) return 0;
        pr_info("proparea: build %s int @%lx = %u\n", be->name, addr, v);
        return 1;
    } else if (kind == BT_LONG) {
        unsigned long long v = b_parse_u64(be->to);
        unsigned long long cur = 0;
        if (!strcmp(be->name, "TIME") && v < 100000000000ULL) v *= 1000ULL;
        if (p_access_process_vm(t, addr, &cur, 8, 0x8) == 8 && cur == v) return 1;
        if (p_access_process_vm(t, addr, &v, 8, 0x9) != 8) return 0;
        pr_info("proparea: build %s long @%lx = %llu\n", be->name, addr, v);
        return 1;
    }
    return 0;
}

static int split_csv(const char *s, char items[8][96], int maxn)
{
    int n = 0;
    const char *p = s;
    while (n < maxn) {
        int l = 0;
        while (*p == ' ') p++;
        while (*p && *p != ',' && l < 95) items[n][l++] = *p++;
        while (l > 0 && items[n][l - 1] == ' ') l--;
        items[n][l] = 0;
        n++;
        if (*p != ',') break;
        p++;
    }
    return n;
}

static int is_array_name(const char *n)
{
    return !strcmp(n, "SUPPORTED_ABIS") || !strcmp(n, "SUPPORTED_32_BIT_ABIS") ||
           !strcmp(n, "SUPPORTED_64_BIT_ABIS") || !strcmp(n, "VERSION.ALL_CODENAMES") ||
           !strcmp(n, "VERSION.ACTIVE_CODENAMES");
}

/* String[] 字段：原地改数组对象（length 在 +8，元素是 4 字节压缩引用，位于 +12）。
 * 元素指向已有 String，改内容会串到其他字段，所以每个元素换一个新 String 再重定向。 */
static int apply_array(struct task_struct *t, struct build_ent *be)
{
    unsigned long slot = 0, s_all = 0, scratch;
    unsigned int arr, len, sklass = 0, e0;
    char items[8][96];
    int n, i, j;

    if (!strcmp(be->name, "VERSION.ACTIVE_CODENAMES")) {
        /* "REL" 时保持原空数组；否则与 ALL_CODENAMES 共用同一个数组对象（同 AOSP 逻辑） */
        if (!build_field_slot_name("VERSION.ALL_CODENAMES", &s_all)) return 0;
        if (!build_field_slot_name(be->name, &slot)) return 0;
        arr = rd32(t, s_all);
        if (!arr) return 0;
        wr32(t, slot, arr);
        pr_info("proparea: build VERSION.ACTIVE_CODENAMES -> ALL_CODENAMES @%x\n", arr);
        return 1;
    }
    if (!build_field_slot(be, &slot)) return 0;
    arr = rd32(t, slot);
    if (!arr) return 0;
    len = rd32(t, arr + 8);
    if (len > 16) return 0;
    n = split_csv(be->to, items, 8);
    if (n <= 0) return 0;
    if ((unsigned int)n > len) {
        pr_err("proparea: build %s array n=%d > len=%u (can't grow)\n", be->name, n, len);
        return 0;
    }
    for (i = 0; i < n; i++)
        if (!items[i][0]) return 0;
    if (len > 0) {
        e0 = rd32(t, arr + 12);
        if (e0) sklass = rd32(t, e0);
    }
    if (!sklass) return 0;

    /* 已一致则不动 */
    if (len == (unsigned int)n) {
        int same = 1;
        for (i = 0; i < n && same; i++) {
            char s[64];
            unsigned int e = rd32(t, arr + 12 + (unsigned long)i * 4);
            if (e && read_str_obj(t, e, s, sizeof(s)) == 0 && !strcmp(s, items[i])) continue;
            same = 0;
        }
        if (same) return 1;
    }
    for (i = 0; i < n; i++) {
        int il = (int)strlen(items[i]);
        if (il < 1 || il >= 92) return 0;
        scratch = alloc_scratch(t, sklass, il * 2);
        if (!scratch) {
            pr_err("proparea: build %s array no scratch\n", be->name);
            return 0;
        }
        wr32(t, scratch + 8, (unsigned int)(il * 2));
        wr32(t, scratch + 12, 0);
        p_access_process_vm(t, scratch + 16, items[i], il, 0x9);
        wr32(t, arr + 12 + (unsigned long)i * 4, (unsigned int)scratch);
    }
    wr32(t, arr + 8, (unsigned int)n);
    pr_info("proparea: build %s array @%x len %u -> %d\n", be->name, arr, len, n);
    return 1;
}

void build_auto_add(const char *name, const char *to)
{
    int i;
    if (!name || !name[0] || !to || !to[0]) return;
    for (i = 0; i < g_nbuild; i++)
        if (!strcmp(g_build[i].name, name)) return;
    if (g_nbuild >= MAX_BUILD) {
        pr_err("proparea: build table full, skip %s\n", name);
        return;
    }
    memset(&g_build[g_nbuild], 0, sizeof(g_build[0]));
    strncat(g_build[g_nbuild].name, name, sizeof(g_build[0].name) - 1);
    strncat(g_build[g_nbuild].to, to, sizeof(g_build[0].to) - 1);
    g_nbuild++;
}

/* 一个属性对应多个 Build 字段 / 派生字段（类型转换、布尔、数组、CPU_ABI 取首元素等） */
void build_derive_from_prop(const char *prop, const char *val)
{
    if (!prop || !val || !val[0]) return;
    if (g_nmap2 > 0) {
        int i;
        char out[96];
        for (i = 0; i < g_nmap2; i++) {
            if (strcmp(g_map2[i].prop, prop)) continue;
            map_transform(g_map2[i].tr, val, out, (int)sizeof(out));
            if (out[0]) build_auto_add(g_map2[i].field, out);
        }
        return;
    }
    if (!strcmp(prop, "ro.build.version.sdk")) {
        build_auto_add("VERSION.SDK", val);
        build_auto_add("VERSION.SDK_INT", val);
        build_auto_add("VERSION.RESOURCES_SDK_INT", val);
    } else if (!strcmp(prop, "ro.build.type")) {
        build_auto_add("TYPE", val);
        build_auto_add("IS_ENG", !strcmp(val, "eng") ? "1" : "0");
        build_auto_add("IS_USERDEBUG", !strcmp(val, "userdebug") ? "1" : "0");
        build_auto_add("IS_USER", !strcmp(val, "user") ? "1" : "0");
    } else if (!strcmp(prop, "ro.product.cpu.abilist64")) {
        char a[96], b[96];
        const char *p = val, *q;
        int l;
        while (*p == ' ') p++;
        q = p;
        while (*q && *q != ',' && (q - p) < 95) q++;
        l = (int)(q - p); memcpy(a, p, (size_t)l); a[l] = 0;
        if (*q == ',') {
            q++;
            while (*q == ' ') q++;
            p = q;
            while (*q && *q != ',' && (q - p) < 95) q++;
            l = (int)(q - p); memcpy(b, p, (size_t)l); b[l] = 0;
        } else b[0] = 0;
        build_auto_add("SUPPORTED_64_BIT_ABIS", val);
        build_auto_add("CPU_ABI", a);
        if (b[0]) build_auto_add("CPU_ABI2", b);
    } else if (!strcmp(prop, "ro.product.cpu.abilist32")) {
        build_auto_add("SUPPORTED_32_BIT_ABIS", val);
    } else if (!strcmp(prop, "ro.product.cpu.abilist")) {
        build_auto_add("SUPPORTED_ABIS", val);
    } else if (!strcmp(prop, "ro.boot.qemu")) {
        build_auto_add("IS_EMULATOR", !strcmp(val, "1") ? "1" : "0");
    } else if (!strcmp(prop, "ro.treble.enabled")) {
        build_auto_add("IS_TREBLE_ENABLED",
                       (val[0] == '1' || !strncmp(val, "true", 4)) ? "1" : "0");
    } else if (!strcmp(prop, "ro.debuggable")) {
        build_auto_add("IS_DEBUGGABLE", (val[0] == '1') ? "1" : "0");
    } else if (!strcmp(prop, "ro.boot.container")) {
        build_auto_add("IS_ARC",
                       (val[0] == '1' || !strncmp(val, "true", 4)) ? "1" : "0");
    } else if (!strcmp(prop, "ro.build.version.all_codenames")) {
        build_auto_add("VERSION.ALL_CODENAMES", val);
        if (!strncmp(val, "REL", 3) && (val[3] == 0 || val[3] == ',')) return;
        build_auto_add("VERSION.ACTIVE_CODENAMES", val);
    }
}

// 把 be->to 写到目标字段：字符串改 String 块/换对象；整型/布尔/长整型直接写；String[] 改数组
int build_apply(struct task_struct *t, struct build_ent *be)
{
    int tl, off, kind;
    unsigned long slot = 0, block = 0, cap = 0, scratch;
    char cur[128];
    unsigned int klass;
    int i, refs;

    if (!be->name[0] || !be->to[0]) return 0;
    if (prim_lookup(be->name, &off, &kind)) return apply_prim(t, be, off, kind);
    if (is_array_name(be->name)) return apply_array(t, be);
    if (!strcmp(be->name, "VERSION.KNOWN_CODENAMES")) {
        pr_err("proparea: build VERSION.KNOWN_CODENAMES not patchable (Set)\n");
        return 0;
    }
    tl = (int)strlen(be->to);
    if (tl < 1 || tl >= 92) return 0;
    if (!build_field_slot(be, &slot)) return 0;
    block = rd32(t, slot);
    if (block < 0x6f000000UL || block > 0x96000000UL) return 0;
    if (read_str_obj(t, block, cur, sizeof(cur)) != 0) {
        /* 空串（如 BASE_OS 初始值 ""）是合法 String：length=0，read_str_obj 会拒绝；
         * 这里放行并强制走 retarget（没有可复用的数据容量）。 */
        if (rd32(t, block + 8) != 0) return 0;
        cur[0] = 0;
    }
    if (!strcmp(cur, be->to)) return 1;          /* 已经是对的 */
    klass = rd32(t, block);
    if (klass < 0x6f000000 || klass > 0x76000000) return 0;

    refs = build_slot_refs(t, (unsigned int)block);
    cap = cur[0] ? build_cap(t, block, klass) : 0;
    if (refs <= 1 && (unsigned long)tl <= cap) {
        wr32(t, block + 8, (unsigned int)(tl * 2));   /* count_ = (length<<1)|0 (Latin1) */
        wr32(t, block + 12, 0);                        /* 清掉旧 hash_code_，令 hashCode 重算 */
        p_access_process_vm(t, block + 16, be->to, tl, 0x9);
        pr_info("proparea: build %s inline @%lx (refs=%d cap=%lu)\n",
                be->name, block, refs, cap);
        return 1;
    }
    scratch = alloc_scratch(t, klass, tl * 2);
    if (!scratch) {
        pr_err("proparea: build %s no scratch len=%d\n", be->name, tl);
        return 0;
    }
    wr32(t, scratch + 8, (unsigned int)(tl * 2));
    wr32(t, scratch + 12, 0);
    p_access_process_vm(t, scratch + 16, be->to, tl, 0x9);
    wr32(t, slot, (unsigned int)scratch);
    pr_info("proparea: build %s retarget slot=%lx -> %s @%lx (refs=%d)\n",
            be->name, slot, be->to, scratch, refs);
    return 1;
}

// 直接把配置想写入的值落到进程内存（原值读取已在 build_apply 内部按当前内容判断）
int sync_one(struct task_struct *t, struct build_ent *be)
{
    if (!be->name[0] || !be->to[0]) return 0;
    return build_apply(t, be) > 0 ? 1 : 0;
}

// 粗粒度扫描：只改长度不变的值（调试用）
int scan_patch_range(struct task_struct *t, unsigned long s, unsigned long e,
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
