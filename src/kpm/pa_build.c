// pa_build.c —— Build 字段改写（改的是 ART 进程内存，不是属性区）
//
// String 对象块：[klass 4B][monitor 4B][length 4B][pad 4B][LATIN1 数据]
// length = 字符数 × 2；Build 的静态字段槽里存的是这个块的地址。
#include "prop_area.h"

struct build_ent g_build[MAX_BUILD];
int g_nbuild;
unsigned long g_slot_base;   /* Build 类静态区锚点（MODEL 字段槽） */
unsigned long g_slot_ver;    /* Build.VERSION 类静态区锚点（SECURITY_PATCH 槽） */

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
    /* ---- 以下为补充覆盖的字段 ---- */
    {"ro.bootloader", "BOOTLOADER"},
    {"gsm.version.baseband", "RADIO"},
    {"ro.build.version.release", "VERSION.RELEASE"},
    {"ro.build.version.incremental", "VERSION.INCREMENTAL"},
    {"ro.build.version.codename", "VERSION.CODENAME"},
    {"ro.build.version.security_patch", "VERSION.SECURITY_PATCH"},
    {"ro.soc.model", "SOC_MODEL"},
    {"ro.soc.manufacturer", "SOC_MANUFACTURER"},
};
#define NBMAP ((int)(sizeof(g_bmap) / sizeof(g_bmap[0])))

const char *field_to_prop(const char *f)
{
    int i;
    for (i = 0; i < NBMAP; i++)
        if (!strcmp(g_bmap[i].field, f)) return g_bmap[i].prop;
    return 0;
}

const char *prop_to_field(const char *p)
{
    int i;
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

    for (i = 0; i < g_nranges && !found; i++) {
        if (range_skip(g_ranges[i][0], g_ranges[i][1])) continue;
        slot = find_ptr_in(t, g_ranges[i][0], g_ranges[i][1],
                           (unsigned int)block, g_ranges[i][1], &found);
    }
    if (!found) {
        found = 0;
        slot = find_ptr_in(t, 0x6f000000UL, 0x71200000UL,
                           (unsigned int)block, 0x71200000UL, &found);
    }
    return found ? slot : 0;
}

static int g_anchor_pid;   /* 锚点属于哪个 pid，换进程就重算 */

void build_reset(void)
{
    g_slot_base = 0;
    g_slot_ver = 0;
    g_anchor_pid = 0;
}

int build_anchor(struct task_struct *t)
{
    /* 同一个进程内锚点不会变：已经算过就直接复用。
     * 不能每次都重算——值被改过之后，真值在内存里已经搜不到了。 */
    if (g_anchor_pid == g_scan_pid && (g_slot_base || g_slot_ver)) return 1;

    g_slot_base = anchor_for(t, "ro.product.model");
    g_slot_ver = anchor_for(t, "ro.build.version.security_patch");
    g_anchor_pid = g_scan_pid;
    pr_info("proparea: anchor build=%lx version=%lx pid=%d\n",
            g_slot_base, g_slot_ver, g_scan_pid);
    return (g_slot_base || g_slot_ver) ? 1 : 0;
}

static int is_version_field(const char *n)
{
    return !strncmp(n, "VERSION.", 8);
}

// 找到 from 字符串 -> 定位 Build 字段槽 -> 长度够就原地改，不够就换一块 String
int build_apply(struct task_struct *t, struct build_ent *be)
{
    int fl = (int)strlen(be->from), tl = (int)strlen(be->to);
    unsigned long hit = 0, block, slot = 0, cap = 0, scratch;
    unsigned int klass;
    int found = 0, i;

    if (fl < 2 || tl < 1) return 0;
    for (i = 0; i < g_nranges && !found; i++) {
        if (range_skip(g_ranges[i][0], g_ranges[i][1])) continue;
        hit = find_string_in(t, g_ranges[i][0], g_ranges[i][1], be->from, fl, &found);
    }
    if (!found) return 0;
    block = hit - 16;
    klass = rd32(t, block);
    if (klass < 0x6f000000 || klass > 0x71200000) return 0;

    found = 0;
    {
        /* 有锚点：只在"这个类的静态区"里找字段槽（±0x800），短值也安全；
         * 没锚点：退回全局扫，但只接受长度 >= 6 的值，避免 "13"/"REL" 这种撞车 */
        unsigned long base = is_version_field(be->name) ? g_slot_ver : g_slot_base;
        if (base) {
            unsigned long lo = base - 0x800, hi = base + 0x800;
            slot = find_ptr_in(t, lo, hi, (unsigned int)block, hi, &found);
        } else if (fl >= 6) {
            slot = find_ptr_in(t, 0x6f000000UL, 0x71200000UL, (unsigned int)block, 0x71200000UL, &found);
            for (i = 0; i < g_nranges && !found; i++) {
                if (range_skip(g_ranges[i][0], g_ranges[i][1])) continue;
                slot = find_ptr_in(t, g_ranges[i][0], g_ranges[i][1], (unsigned int)block, g_ranges[i][1], &found);
            }
        }
    }
    if (!found) {
        pr_err("proparea: build %s slot not found for %lx\n", be->name, block);
        return 0;
    }
    /* 顺手把第一次找到的槽记成锚点，后面同类字段就有窗口可用了 */
    if (!is_version_field(be->name) && !g_slot_base) g_slot_base = slot;
    if (is_version_field(be->name) && !g_slot_ver) g_slot_ver = slot;

    {
        unsigned long nb = 0;
        unsigned long a;
        for (a = block + 16; a < block + 0x800; a += 8) {
            if (rd32(t, a) == klass) { nb = a; break; }   // 下一个对象起始 = 本块容量
        }
        if (nb > block + 16) cap = nb - (block + 16);
    }
    /* 同一个 String 被多个字段引用（真值相同的 interned 串，比如 "Google" 同时是
     * MANUFACTURER 和 SOC_MANUFACTURER）时，原地改会把另一个字段一起改掉。
     * 这种只能"换对象"，把目标字段的槽指向新串。 */
    {
        unsigned long lo = slot > 0x800 ? slot - 0x800 : 0;
        unsigned long hi = slot + 0x800, q;
        int refs = 0;
        for (q = lo; q < hi; q += 4)
            if (rd32(t, q) == (unsigned int)block) refs++;
        if (refs > 1) cap = 0;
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

// 从真实属性区取原值当 from；取不到就退化成本身（applied=0 也说明值已经对了）
int sync_one(struct task_struct *t, struct build_ent *be)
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
