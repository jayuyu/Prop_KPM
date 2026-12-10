// 测试：KPM 里能否用 kallsyms_lookup_name 解析非导出符号
#include <compiler.h>
#include <kpmodule.h>
#include <linux/printk.h>
#include <linux/kallsyms.h>
#include <ktypes.h>
#include <common.h>
#include <kputils.h>

KPM_NAME("kpm-lookup-test");
KPM_VERSION("0.0.1");
KPM_LICENSE("GPL v2");
KPM_DESCRIPTION("kallsyms lookup test");

extern unsigned long (*kallsyms_lookup_name)(const char *name);

static long t_init(const char *args, const char *event, void *reserved)
{
    (void)args;
    (void)event;
    (void)reserved;
    pr_info("lookup-test: fn=%px\n", kallsyms_lookup_name);
    if (kallsyms_lookup_name) {
        pr_info("lookup-test: shmem_file_setup=%lx vm_mmap=%lx fd_install=%lx vm_%lx\n",
                kallsyms_lookup_name("shmem_file_setup"),
                kallsyms_lookup_name("vm_mmap"),
                kallsyms_lookup_name("fd_install"),
                kallsyms_lookup_name("vmalloc"));
    }
    return 0;
}

static long t_exit(void *reserved)
{
    (void)reserved;
    return 0;
}

KPM_INIT(t_init);
KPM_EXIT(t_exit);
