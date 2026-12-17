// kpm-proparea 公共声明
//
// 模块划分：
//   pa_kern.c   内核符号解析、内存/任务工具、read_all
//   pa_conf.c   配置解析、包名→uid、镜像生命周期
//   pa_image.c  属性区镜像构造（patch_key / build_image / read_key_real）
//   pa_prop.c   属性采集 hook（openat / readlinkat / d_path）
//   pa_build.c  Build 字段改写（进程内存）
//   pa_scan.c   调试扫描（scan / patch / dump / poke）
//   pa_main.c   KPM_INIT / KPM_CTL0 / KPM_EXIT
#ifndef PROP_AREA_H
#define PROP_AREA_H

#include <compiler.h>
#include <kpmodule.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/kallsyms.h>
#include <ktypes.h>
#include <common.h>
#include <kputils.h>
#include <syscall.h>
#include <asm/current.h>
#include <uapi/asm-generic/unistd.h>

#define CONF_PATH  "/data/adb/kp-next/prop_area.conf"
#define PKG_LIST   "/data/system/packages.list"
#define PROP_DIR   "/dev/__properties__/"
#define SCAN_CONF  "/data/adb/kp-next/scan.conf"

#define MAX_CTX    64      /* 属性区镜像缓存槽（配置 ctx + 运行时按需，统一缓存共享） */
#define MAX_KEYS   512
#define MAX_UIDS   128     /* 每个 package 一个 uid；之前 16 会静默丢掉第 17 个之后的 App */
#define MAX_PKGS   128
#define MAX_HITS   8
#define MAX_RANGES 64
#define MAX_BUILD  96

#define CTX_LEN  96
#define KEY_LEN  92
#define VAL_LEN  92
#define PKG_LEN  96

#define PROP_AREA_MAGIC   0x504f5250u
#define PROP_AREA_VERSION 0xfc6ed0abu

// BTF 偏移（本机 5.10.149-android13-4-00002-gca169caca7bb）
#define OFF_TASK_MM           0x518
#define OFF_TASK_REAL_PARENT  0x5D8
#define OFF_TASK_COMM         0x790
#define OFF_MM_MMAP_LOCK      0x70   /* BTF: mm_struct.mmap_lock（匿名 union 内，union 偏移 0） */
#define OFF_VMA_START         0x0
#define OFF_VMA_END           0x8
#define OFF_VMA_FILE          0xA0
#define OFF_VMA_FLAGS         0x50
#define OFF_FILE_INODE        0x20
#define OFF_FILE_COUNT        0x38
#define OFF_INODE_MODE        0x0
#define OFF_INODE_UID         0x4
#define OFF_INODE_GID         0x8
#define OFF_INODE_SIZE        0x50

#define K_O_RDONLY   0
#define K_O_CLOEXEC  02000000
#define K_PROT_READ  1
#define K_MAP_SHARED 1
#define K_MAP_FIXED  0x10
#define K_S_IFREG    0100000

// 0 = 只匹配/打日志（安全）；1 = 在 before_openat 里手工装 fd
#ifndef ENABLE_FD_INJECT
#define ENABLE_FD_INJECT 0
#endif

// 1 = open 返回后 replace_fd（当前方案）；0 = before_openat 注入
#ifndef USE_REPLACE_FD
#define USE_REPLACE_FD 1
#endif

struct file;
struct inode;
struct mm_struct;
struct vm_area_struct;

// ---- pa_kern.c：运行时解析的内核函数 ----
extern unsigned long (*k_lookup)(const char *);
extern struct file *(*p_filp_open)(const char *, int, int);
extern int (*p_filp_close)(struct file *, void *);
extern long (*p_kernel_read)(struct file *, void *, unsigned long, long long *);
extern long (*p_kernel_write)(struct file *, const void *, unsigned long, long long *);
extern void *(*p_vmalloc)(unsigned long);
extern void (*p_vfree)(const void *);
extern struct file *(*p_shmem_file_setup)(const char *, long long, unsigned long);
extern int (*p_get_unused_fd_flags)(unsigned int);
extern void (*p_fd_install)(unsigned int, struct file *);
extern void (*p_fput)(struct file *);
extern int (*p_replace_fd)(unsigned int, struct file *, unsigned int);
extern struct file *(*p_fget)(unsigned int);
extern int (*p_access_process_vm)(struct task_struct *, unsigned long, void *, int, unsigned int);
extern void *(*p_find_get_pid)(int);
extern struct task_struct *(*p_get_pid_task)(void *, unsigned int);
extern void (*p_put_task_struct)(struct task_struct *);
extern unsigned long (*p_vm_mmap)(struct file *, unsigned long, unsigned long, unsigned long,
                                 unsigned long, unsigned long);
extern struct vm_area_struct *(*p_find_vma)(struct mm_struct *, unsigned long);
extern void (*p_down_read)(void *);
extern void (*p_up_read)(void *);
extern void (*p_down_write)(void *);
extern void (*p_up_write)(void *);
extern unsigned long (*p_do_mmap)(struct file *, unsigned long, unsigned long,
                                  unsigned long, unsigned long, unsigned long,
                                  unsigned long *, void *);
/* 读取 ART String 对象内容（本机 glen=字符数×2 的约定）；成功返回 0 */
int read_str_obj(struct task_struct *t, unsigned long obj, char *out, int outlen);
/* 时间戳（动态属性 TTL 刷新用）；解析失败时为 0 */
extern unsigned long long (*p_ktime_get_ns)(void);
extern unsigned long *p_jiffies;

// ---- pa_image.c：每个 ctx 一份假属性区 ----
struct pimg {
    char ctx[CTX_LEN];
    struct file *img;
    struct file *real;
    struct inode *real_ino;
    unsigned long size;
    unsigned int snap_used;   /* 真实区 header: bytes_used（用于判断镜像是否过期） */
    unsigned int snap_serial; /* 真实区 header: serial */
    unsigned long long stamp; /* 构建时刻（ns）；TTL 到了就重建，保证动态属性新鲜 */
    volatile int ready;       /* 1 = 字段已初始化完（release 发布，acquire 读取） */
};
extern struct pimg g_imgs[MAX_CTX];
extern int g_nctx;
extern bool g_ready;
/* 作用域：0=只对配置的 uid 生效（默认），1=所有普通 App（uid>=10000）生效；
 * init/系统/HAL/root/shell 始终保留真值 */
extern int g_scope_all;
/* Build.* 进程内存改写开关：ART 各版本 String 布局不一致，默认关闭，只有配置
 * 里显式写 buildmem=1 才跑。属性层（ro.product.*）不依赖它。 */
extern int g_buildmem;
int key_forbidden(const char *k);
int find_img(const char *ctx);
/* 按需造一份镜像（不缓存），调用方负责 fput；失败返回 0 */
struct file *build_fresh(const char *ctx);
/* 整机模式：直接改写真实属性区文件（tmpfs 共享页），所有进程立刻可见 */
int patch_real_areas(void);
/* 还原 patch_real_areas 改过的区域（disable / 切回单 App / unload 时调用） */
void restore_real_areas(void);
/* 取一份带引用的镜像：命中缓存且真实区没变直接复用；变了就重建；没有就新建。
 * 返回的 file 已 +1 引用，调用方用完 p_fput。失败返回 0。 */
struct file *img_acquire(const char *ctx);
/* 配置里的 key 建索引，patch 扫描时按首字节过滤（避免 512 key × 32K 位置全量 memcmp） */
void keys_index_init(void);
/* 取缓存槽的 file 引用（不构建）；未就绪返回 0 */
struct file *img_ref_slot(int idx);

// ---- pa_conf.c：配置 ----
extern char g_keys[MAX_KEYS][KEY_LEN];
extern char g_vals[MAX_KEYS][VAL_LEN];
extern int g_nkeys;
extern char g_pkgs[MAX_PKGS][PKG_LEN];
extern int g_npkgs;
extern uid_t g_uids[MAX_UIDS];
extern int g_nuids;
extern char g_ctxs[MAX_CTX][CTX_LEN];
extern int g_nctxnames;

// ---- pa_build.c：Build 字段 ----
struct build_ent { char name[48]; char from[96]; char to[96]; };
extern struct build_ent g_build[MAX_BUILD];
extern int g_nbuild;
extern unsigned long g_slot_base;   /* Build 类静态区锚点（MODEL 槽） */
extern unsigned long g_slot_ver;    /* Build.VERSION 类静态区锚点（SECURITY_PATCH 槽） */
void build_reset(void);
void build_auto_add(const char *name, const char *to);
void build_derive_from_prop(const char *prop, const char *val);
void build_layout_load(void);
void pa_img_reset_after_fork(void);
void pa_prop_reset_after_fork(void);

// ---- pa_scan.c：调试扫描 ----
extern int g_scan_pid;
extern unsigned long g_ranges[MAX_RANGES][2];
extern int g_nranges;

// ---- pa_prop.c：d_path inline hook ----
typedef char *(*d_path_fn_t)(const void *, char *, int);
extern void *g_d_path;
extern d_path_fn_t orig_d_path;

// ---- 结构体字段偏移小工具 ----
static inline void *task_mm(void *t) { return *(void **)((char *)t + OFF_TASK_MM); }
static inline void *task_parent(void *t) { return *(void **)((char *)t + OFF_TASK_REAL_PARENT); }
static inline const char *task_comm(void *t) { return (const char *)t + OFF_TASK_COMM; }
static inline struct inode *file_inode_(struct file *f)
{
    return *(struct inode **)((char *)f + OFF_FILE_INODE);
}
static inline struct file *vma_file(void *v) { return *(struct file **)((char *)v + OFF_VMA_FILE); }
static inline unsigned long vma_flags(void *v) { return *(unsigned long *)((char *)v + OFF_VMA_FLAGS); }
static inline unsigned long vma_start(void *v) { return *(unsigned long *)((char *)v + OFF_VMA_START); }
static inline unsigned long vma_end(void *v) { return *(unsigned long *)((char *)v + OFF_VMA_END); }
static inline unsigned long inode_size(struct inode *i)
{
    return *(unsigned long *)((char *)i + OFF_INODE_SIZE);
}
static inline void get_file_(struct file *f)
{
    __atomic_add_fetch((long *)((char *)f + OFF_FILE_COUNT), 1, __ATOMIC_RELAXED);
}
static inline void mark_inode_root(struct inode *i)
{
    *(unsigned int *)((char *)i + OFF_INODE_UID) = 0;
    *(unsigned int *)((char *)i + OFF_INODE_GID) = 0;
    *(unsigned short *)((char *)i + OFF_INODE_MODE) = (unsigned short)(K_S_IFREG | 0444);
}

// ---- pa_kern.c ----
int parse_uint(const char *s, unsigned long *out);
int hexval(char ch);
void *read_all(const char *path, unsigned long *out_len);
unsigned int rd32(struct task_struct *t, unsigned long a);
unsigned char rd8(struct task_struct *t, unsigned long a);
int wr32(struct task_struct *t, unsigned long a, unsigned int v);
unsigned long find_string_in(struct task_struct *t, unsigned long s, unsigned long e,
                             const char *text, int len, int *found);
unsigned long find_text_in(struct task_struct *t, unsigned long s, unsigned long e,
                           const char *needle, int nl, int *found);
unsigned long find_ptr_in(struct task_struct *t, unsigned long s, unsigned long e,
                          unsigned int val, unsigned long maxlo, int *found);
unsigned long find_scratch(struct task_struct *t, unsigned long s, unsigned long e,
                           unsigned int klass, int need,
                           unsigned long *used, int nused);

// ---- pa_conf.c ----
void trim(char *s);
int add_key(const char *k, const char *v);
void add_uid(uid_t u);
bool uid_target(uid_t u);
void resolve_packages(void);
void free_images(void);
void load_conf(void);

// ---- pa_image.c ----
int patch_key(void *area, unsigned long sz, const char *key, const char *val);
int build_image(const char *ctx);
int img_all_config_ready(void);
int read_key_real(const char *key, char *out, int outlen);
int match_ctx(const char *path);

// ---- pa_prop.c ----
void before_readlinkat(hook_fargs4_t *args, void *udata);
void after_openat(hook_fargs4_t *args, void *udata);
void before_openat(hook_fargs4_t *args, void *udata);
void after_priv_change(hook_fargs4_t *args, void *udata);
void after_clone(hook_fargs4_t *args, void *udata);
char *my_d_path(const void *path, char *buf, int buflen);

// ---- pa_build.c ----
const char *field_to_prop(const char *f);
const char *prop_to_field(const char *p);
int build_anchor(struct task_struct *t);
int build_apply(struct task_struct *t, struct build_ent *be);
int sync_one(struct task_struct *t, struct build_ent *be);
int scan_patch_range(struct task_struct *t, unsigned long s, unsigned long e,
                     struct build_ent *be, unsigned long *total);

// ---- pa_scan.c ----
int scan_range(struct task_struct *t, unsigned long start, unsigned long end,
               const char *needle, int nlen, int do_write, const char *repl,
               unsigned long *total);
int read_conf_pid(void);
int scan_task(struct task_struct *t, const char *needle, int nlen,
              int do_write, const char *repl);

#endif // PROP_AREA_H
