// pa_conf.c —— 配置解析、包名→uid、镜像生命周期
#include "prop_area.h"

char g_keys[MAX_KEYS][KEY_LEN];
char g_vals[MAX_KEYS][VAL_LEN];
int g_nkeys;
char g_pkgs[MAX_PKGS][PKG_LEN];
int g_npkgs;
uid_t g_uids[MAX_UIDS];
int g_nuids;
char g_ctxs[MAX_CTX][CTX_LEN];
int g_nctxnames;

/* 整机模式：所有进程（除 init）都拿假镜像 */
int g_scope_all;
/* Build 内存改写（默认关） */
int g_buildmem;

/* 键限制规则可放在 /data/adb/kp-next/key_rules.conf（allow <完整键> / forbid <前缀>）；
 * 没有该文件时回退内置的 Android 通用规则。 */
#define MAX_KALLOW 24
#define MAX_KFORBID 48
static char g_kallow[MAX_KALLOW][64];
static int g_nkallow;
static char g_kforbid[MAX_KFORBID][64];
static int g_nkforbid;
static int g_krules_loaded;

static void load_key_rules(void)
{
    unsigned long sz = 0;
    char *buf, *line;
    size_t pos = 0;

    g_nkallow = g_nkforbid = 0;
    g_krules_loaded = 0;
    buf = read_all("/data/adb/kp-next/key_rules.conf", &sz);
    if (!buf) return;
    while (pos < sz) {
        char *nl = memchr(buf + pos, '\n', sz - pos);
        char *p, *key;
        if (nl) *nl = 0;
        line = buf + pos;
        trim(line);
        if (line[0] && line[0] != '#') {
            p = line;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (*p) *p++ = 0;
            while (*p == ' ' || *p == '\t') p++;
            key = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            *p = 0;
            if (key[0]) {
                if (!strcmp(line, "allow") && g_nkallow < MAX_KALLOW)
                    strncat(g_kallow[g_nkallow++], key, 63);
                else if (!strcmp(line, "forbid") && g_nkforbid < MAX_KFORBID)
                    strncat(g_kforbid[g_nkforbid++], key, 63);
            }
        }
        if (!nl) break;
        pos = (size_t)(nl - buf) + 1;
    }
    p_vfree(buf);
    g_krules_loaded = (g_nkallow || g_nkforbid);
    pr_info("proparea: key rules loaded allow=%d forbid=%d\n", g_nkallow, g_nkforbid);
}

/* 会改坏系统的键：整机模式下尤其危险，直接拒绝 */
int key_forbidden(const char *k)
{
    /* Build 字段需要读这些键：单独放行（仅单 App 生效时影响很小） */
    static const char *allow[] = {
        "ro.boot.qemu", "ro.boot.container", "ro.boot.hardware.sku",
        "ro.boot.product.hardware.sku"
    };
    static const char *bad[] = {
        "ro.boot.", "ro.secure",
        "init.svc.", "persist.", "ro.crypto.", "sys.", "ro.adb.", "ro.kernel.",
        "ro.zygote", "ro.dalvik."
    };
    int i;
    if (g_krules_loaded) {
        for (i = 0; i < g_nkallow; i++)
            if (!strcmp(k, g_kallow[i])) return 0;
        for (i = 0; i < g_nkforbid; i++)
            if (!strncmp(k, g_kforbid[i], strlen(g_kforbid[i]))) return 1;
        return 0;
    }
    for (i = 0; i < (int)(sizeof(allow) / sizeof(allow[0])); i++)
        if (!strcmp(k, allow[i])) return 0;
    for (i = 0; i < (int)(sizeof(bad) / sizeof(bad[0])); i++)
        if (!strncmp(k, bad[i], strlen(bad[i]))) return 1;
    return 0;
}

/* 不阻止、但明确告警的高风险键。
 * 实测：整机模式把 ro.hardware 改成 qcom 后，Pixel 相机 HAL 每次启动都 abort
 * （OrioleDeviceContext does not support current device qcom），系统被拖到卡死。 */
/* 不阻止、但明确告警的高风险键。
 * 实测：整机模式把 ro.hardware 改成 qcom 后，Pixel 相机 HAL 每次启动都 abort
 * （OrioleDeviceContext does not support current device qcom），系统被拖到卡死。 */
static const char *key_risk_hint(const char *k)
{
    if (!strncmp(k, "ro.hardware", 11))
        return "硬件标识：厂商 HAL 会按它选实现，改动可能导致相机等 HAL 反复崩溃";
    if (!strncmp(k, "ro.board.platform", 17))
        return "硬件平台标识：部分厂商 HAL/服务依赖它，改动可能导致 HAL 初始化失败";
    if (!strncmp(k, "ro.boot.hardware", 16))
        return "boot 硬件标识：只读且被 init/HAL 使用，改动风险高";
    return 0;
}

void trim(char *s)
{
    char *p = s;
    size_t n;
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
}

static int find_key(const char *k)
{
    int i;
    for (i = 0; i < g_nkeys; i++)
        if (!strcmp(g_keys[i], k)) return i;
    return -1;
}

int add_key(const char *k, const char *v)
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

void add_uid(uid_t u)
{
    int i;
    for (i = 0; i < g_nuids; i++) if (g_uids[i] == u) return;
    if (g_nuids < MAX_UIDS) g_uids[g_nuids++] = u;
}

bool uid_target(uid_t u)
{
    int i;
    for (i = 0; i < g_nuids; i++) if (g_uids[i] == u) return true;
    return false;
}

// /data/system/packages.list: "<pkg> <uid> <debug> <dataDir> ..."
void resolve_packages(void)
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

// 解析配置；每次 reload 前先 free_images()（缓存在 pa_image.c）
void load_conf(void)
{
    unsigned long sz = 0;
    char *buf, *line, *nl;
    unsigned long pos = 0;
    int i;

    load_key_rules();

    g_nkeys = 0;
    g_npkgs = 0;
    g_nuids = 0;
    g_nctxnames = 0;
    g_nranges = 0;
    g_scan_pid = 0;
    g_nbuild = 0;
    /* 关键：scope 必须每次从配置重读。之前漏了这行，切回「仅 App」后
     * g_scope_all 还是 1，整机伪装会一直生效到重启。 */
    g_scope_all = 0;
    g_buildmem = 0;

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
                    // build.MODEL=值 / build.MODEL.from=原值
                    char *dot = strstr(line + 6, ".from");
                    int nmlen = dot ? (int)(dot - (line + 6)) : (int)strlen(line + 6);
                    int idx = -1, j;
                    if (nmlen > (int)sizeof(g_build[0].name) - 1)
                        nmlen = (int)sizeof(g_build[0].name) - 1;
                    for (j = 0; j < g_nbuild; j++) {
                        if (!strncmp(g_build[j].name, line + 6, (size_t)nmlen) &&
                            g_build[j].name[nmlen] == 0) { idx = j; break; }
                    }
                    if (idx < 0 && g_nbuild < MAX_BUILD) {
                        idx = g_nbuild++;
                        memset(&g_build[idx], 0, sizeof(g_build[idx]));
                        memcpy(g_build[idx].name, line + 6, (size_t)nmlen);
                    } else if (idx < 0) {
                        /* 表满：只记日志，不要 continue（会跳过行推进导致死循环） */
                        pr_err("proparea: skip build.%s (build table full, max %d)\n",
                               line + 6, MAX_BUILD);
                    }
                    if (idx >= 0) {
                        if (dot) strncat(g_build[idx].from, eq + 1, sizeof(g_build[idx].from) - 1);
                        else strncat(g_build[idx].to, eq + 1, sizeof(g_build[idx].to) - 1);
                    }
                } else if (strcmp(line, "scope") == 0) {
                    g_scope_all = (strcmp(eq + 1, "all") == 0);
                    pr_info("proparea: scope=%s\n", g_scope_all ? "all" : "app");
                } else if (strcmp(line, "buildmem") == 0) {
                    g_buildmem = (eq[1] == '1');
                    pr_info("proparea: buildmem=%d\n", g_buildmem);
                } else if (key_forbidden(line)) {
                    pr_err("proparea: refuse %s (protected key)\n", line);
                } else if (g_nkeys < MAX_KEYS && strlen(line) < KEY_LEN &&
                           strlen(eq + 1) < VAL_LEN) {
                    const char *hint = key_risk_hint(line);
                    if (hint)
                        pr_warn("proparea: RISK %s: %s\n", line, hint);
                    memset(g_keys[g_nkeys], 0, KEY_LEN);
                    memset(g_vals[g_nkeys], 0, VAL_LEN);
                    strncat(g_keys[g_nkeys], line, KEY_LEN - 1);
                    strncat(g_vals[g_nkeys], eq + 1, VAL_LEN - 1);
                    g_nkeys++;
                } else {
                    /* 名字 >32 或值 >91 会在这一步被丢掉，必须留日志，否则用户以为生效了 */
                    pr_err("proparea: skip %s (key/value too long or key table full)\n", line);
                }
            }
        }
        if (!nl) break;
        pos += (unsigned long)(nl - line) + 1;
        line = nl + 1;
    }
    p_vfree(buf);

    /* build.FIELD=值 自动映射到对应属性键，保证属性区与 Build 一致。
     * 注意：用户显式写了的属性键优先。否则配置里残留的 build.MODEL=S
     * 会把刚填的 ro.product.model=SM-S918B 覆盖成 S（线上踩过）。 */
    for (i = 0; i < g_nbuild; i++) {
        const char *pk;
        if (!g_build[i].name[0] || !g_build[i].to[0]) continue;
        pk = field_to_prop(g_build[i].name);
        if (!pk) continue;
        if (key_forbidden(pk)) continue;
        if (find_key(pk) >= 0) continue;      /* 显式属性优先 */
        add_key(pk, g_build[i].to);
    }

    /* 反向：用户只改了 ro.product.* 这类属性时，自动补一条 build.X，
     * 否则属性是假的、而 DTR 读到的 Build.MODEL 还是真值（"打开还是老样子"）。 */
    {
        int nk = g_nkeys;
        for (i = 0; i < nk; i++) {
            const char *f = prop_to_field(g_keys[i]);
            int j, have = 0;
            if (!g_vals[i][0]) continue;
            if (f) {
                for (j = 0; j < g_nbuild; j++)
                    if (!strcmp(g_build[j].name, f)) { have = 1; break; }
                if (!have) {
                    if (g_nbuild >= MAX_BUILD) {
                        pr_err("proparea: build table full, skip auto %s\n", f);
                    } else {
                        memset(&g_build[g_nbuild], 0, sizeof(g_build[0]));
                        strncat(g_build[g_nbuild].name, f, sizeof(g_build[0].name) - 1);
                        strncat(g_build[g_nbuild].to, g_vals[i], sizeof(g_build[0].to) - 1);
                        g_nbuild++;
                    }
                }
            }
            /* 一个属性对应多个 Build 字段（如 ro.build.version.sdk → VERSION.SDK +
             * VERSION.SDK_INT + RESOURCES_SDK_INT，ro.build.type → TYPE + IS_*） */
            build_derive_from_prop(g_keys[i], g_vals[i]);
        }
    }

    /* 先建 key 索引再预构建镜像：否则 patch 扫描时桶链还没初始化 */
    build_layout_load();
    keys_index_init();
    for (i = 0; i < g_nctxnames; i++) build_image(g_ctxs[i]);
    resolve_packages();
    pr_info("proparea: cfg pkgs=%d uids=%d keys=%d ctx=%d scope=%s\n",
            g_npkgs, g_nuids, g_nkeys, g_nctx, g_scope_all ? "all" : "app");
}
