// pa_scan.c —— 调试扫描（ctl0 scan/patch/dump/poke 用）
#include "prop_area.h"

int g_scan_pid;
unsigned long g_ranges[MAX_RANGES][2];
int g_nranges;

// 在 [start,end) 里找 needle；do_write=1 时原地覆盖成 repl（长度必须一致）
int scan_range(struct task_struct *t, unsigned long start, unsigned long end,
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

int read_conf_pid(void)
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

// scan.conf 第一行 pid，之后每行一个 "start-end" 区间
int scan_task(struct task_struct *t, const char *needle, int nlen,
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
    nl = strchr(line, '\n');            // 第一行是 pid，跳过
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
