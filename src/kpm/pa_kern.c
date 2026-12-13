// pa_kern.c —— 内核函数解析 + 进程内存工具
//
// KPM 符号表只含预设导出符号，其余函数用 kallsyms_lookup_name 运行时解析。
#include "prop_area.h"

unsigned long (*k_lookup)(const char *);
struct file *(*p_filp_open)(const char *, int, int);
int (*p_filp_close)(struct file *, void *);
long (*p_kernel_read)(struct file *, void *, unsigned long, long long *);
long (*p_kernel_write)(struct file *, const void *, unsigned long, long long *);
void *(*p_vmalloc)(unsigned long);
void (*p_vfree)(const void *);
struct file *(*p_shmem_file_setup)(const char *, long long, unsigned long);
int (*p_get_unused_fd_flags)(unsigned int);
void (*p_fd_install)(unsigned int, struct file *);
void (*p_fput)(struct file *);
int (*p_replace_fd)(unsigned int, struct file *, unsigned int);
struct file *(*p_fget)(unsigned int);
int (*p_access_process_vm)(struct task_struct *, unsigned long, void *, int, unsigned int);
void *(*p_find_get_pid)(int);
struct task_struct *(*p_get_pid_task)(void *, unsigned int);
void (*p_put_task_struct)(struct task_struct *);
unsigned long (*p_vm_mmap)(struct file *, unsigned long, unsigned long, unsigned long,
                           unsigned long, unsigned long);
struct vm_area_struct *(*p_find_vma)(struct mm_struct *, unsigned long);
unsigned long long (*p_ktime_get_ns)(void);
unsigned long *p_jiffies;

int parse_uint(const char *s, unsigned long *out)
{
    unsigned long v = 0;
    int any = 0;
    while (*s == ' ' || *s == '\t') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (unsigned long)(*s - '0'); s++; any = 1; }
    if (!any) return -1;
    *out = v;
    return 0;
}

int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

void *read_all(const char *path, unsigned long *out_len)
{
    struct file *f;
    unsigned long sz;
    long long pos = 0;
    void *buf;

    f = p_filp_open(path, K_O_RDONLY, 0);
    if (!f || (unsigned long)f >= (unsigned long)-4095) return 0;
    sz = inode_size(file_inode_(f));
    if (sz == 0 || sz > (4u << 20)) { p_filp_close(f, 0); return 0; }
    buf = p_vmalloc(sz);
    if (!buf) { p_filp_close(f, 0); return 0; }
    if (p_kernel_read(f, buf, sz, &pos) != (long)sz) {
        p_vfree(buf);
        p_filp_close(f, 0);
        return 0;
    }
    p_filp_close(f, 0);
    *out_len = sz;
    return buf;
}

unsigned int rd32(struct task_struct *t, unsigned long a)
{
    unsigned int v = 0;
    if (p_access_process_vm(t, a, &v, 4, 0x8) != 4) return 0;   // 0x8 = FOLL_FORCE
    return v;
}

unsigned char rd8(struct task_struct *t, unsigned long a)
{
    unsigned char v = 0;
    if (p_access_process_vm(t, a, &v, 1, 0x8) != 1) return 0;
    return v;
}

// 找 STRING 对象里的数据，而不是随便一处子串：
//   [klass 4B][monitor 4B][length 4B][pad 4B][data]
// 命中 A 必须满足：rd32(A-16) 是 heap 里的 klass、rd32(A-8)==2*len、A[len]==0
unsigned long find_string_in(struct task_struct *t, unsigned long s, unsigned long e,
                             const char *text, int len, int *found)
{
    const unsigned long chunk = 1UL << 16;
    char *buf = p_vmalloc(chunk);
    unsigned long p;
    if (!buf) return 0;
    for (p = s + 16; p < e; p += chunk) {
        int n = (int)((e - p) < chunk ? (e - p) : chunk);
        int i;
        if (p_access_process_vm(t, p, buf, n, 0x8) != n) continue;
        for (i = 0; i + len <= n; i++) {
            unsigned long a = p + (unsigned long)i;
            unsigned int klass, glen;
            if (memcmp(buf + i, text, (size_t)len) != 0) continue;
            klass = rd32(t, a - 16);
            if (klass < 0x6f000000 || klass > 0x71200000) continue;  // 不是 String
            glen = rd32(t, a - 8);
            if (glen != (unsigned int)(len * 2)) continue;           // 长度按字节计
            if (rd8(t, a + (unsigned long)len) != 0) continue;       // 后面还有字符
            *found = 1;
            p_vfree(buf);
            return a;
        }
    }
    p_vfree(buf);
    return 0;
}

int wr32(struct task_struct *t, unsigned long a, unsigned int v)
{
    return p_access_process_vm(t, a, &v, 4, 0x9) == 4;         // 0x9 = 写
}

// 在 [s,e) 里找一段字节，返回地址（找不到返回 0）
unsigned long find_text_in(struct task_struct *t, unsigned long s, unsigned long e,
                           const char *needle, int nl, int *found)
{
    const unsigned long chunk = 1UL << 16;
    char *buf = p_vmalloc(chunk);
    unsigned long p;
    if (!buf) return 0;
    for (p = s; p < e; p += chunk) {
        int len = (int)((e - p) < chunk ? (e - p) : chunk);
        int i;
        if (p_access_process_vm(t, p, buf, len, 0x8) != len) continue;
        for (i = 0; i + nl <= len; i++) {
            if (memcmp(buf + i, needle, (size_t)nl) != 0) continue;
            *found = 1;
            p_vfree(buf);
            return p + (unsigned long)i;
        }
    }
    p_vfree(buf);
    return 0;
}

// 按 4 字节对齐找值为 val 的指针字（Build 静态字段槽）
unsigned long find_ptr_in(struct task_struct *t, unsigned long s, unsigned long e,
                          unsigned int val, unsigned long maxlo, int *found)
{
    const unsigned long chunk = 1UL << 16;
    char *buf = p_vmalloc(chunk);
    unsigned long p;
    if (!buf) return 0;
    for (p = s; p < e; p += chunk) {
        int len = (int)((e - p) < chunk ? (e - p) : chunk);
        int i;
        if (p_access_process_vm(t, p, buf, len, 0x8) != len) continue;
        for (i = 0; i + 4 <= len; i += 4) {
            unsigned int w;
            memcpy(&w, buf + i, 4);
            if (w != val) continue;
            if (p + (unsigned long)i >= maxlo) continue;
            *found = 1;
            p_vfree(buf);
            return p + (unsigned long)i;
        }
    }
    p_vfree(buf);
    return 0;
}

// 找一块可用的 String 对象空间：klass 匹配、length 够、内容是可见 ASCII
unsigned long find_scratch(struct task_struct *t, unsigned long s, unsigned long e,
                           unsigned int klass, int need)
{
    const unsigned long chunk = 1UL << 16;
    char *buf = p_vmalloc(chunk);
    unsigned long p;
    if (!buf) return 0;
    for (p = s; p < e; p += chunk) {
        int len = (int)((e - p) < chunk ? (e - p) : chunk);
        int i;
        if (p_access_process_vm(t, p, buf, len, 0x8) != len) continue;
        for (i = 0; i + 16 + need <= len; i += 8) {
            unsigned int k, l, q;
            int ok = 1;
            memcpy(&k, buf + i, 4);
            if (k != klass) continue;
            memcpy(&l, buf + i + 8, 4);
            if ((int)l < need || (int)l > need + 0x100) continue;
            for (q = 0; q < (unsigned int)need; q++) {
                unsigned char ch = (unsigned char)buf[i + 16 + q];
                if (ch != 0 && (ch < 0x20 || ch > 0x7e)) { ok = 0; break; }
            }
            if (!ok) continue;
            p_vfree(buf);
            return p + (unsigned long)i;
        }
    }
    p_vfree(buf);
    return 0;
}
