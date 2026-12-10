// kpm-prop-probe 鈥斺€?鏈€灏忛獙璇侊細鐩爣 uid 鎵撳紑 /dev/__properties__/* 鏃舵墦鏃ュ織锛堝彧璇昏瀵燂級

#include <compiler.h>
#include <kpmodule.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/cred.h>
#include <asm/current.h>
#include <ktypes.h>
#include <common.h>
#include <kputils.h>
#include <syscall.h>
#include <uapi/asm-generic/unistd.h>

KPM_NAME("kpm-prop-probe");
KPM_VERSION("0.1.0");
KPM_LICENSE("GPL v2");
KPM_AUTHOR("you");
KPM_DESCRIPTION("observe property area opens (read-only)");

static uid_t g_uid = 0;   // com.collector.device

static void before_openat(hook_fargs4_t *args, void *udata)
{
    const char __user *fn = (const char __user *)syscall_argn(args, 1);
    char path[160];

    (void)udata;
    if (g_uid && current_uid() != g_uid) return;
    if (compat_strncpy_from_user(path, fn, sizeof(path)) <= 0) return;
    if (!strstr(path, "__properties__")) return;

    pr_info("prop-probe: open %s\n", path);
}

static long probe_init(const char *args, const char *event, void *reserved)
{
    hook_err_t e;
    (void)event;
    (void)reserved;
    (void)args;

    e = hook_syscalln(__NR_openat, 4, before_openat, NULL, NULL);
    pr_info("prop-probe: init, hook rc=%d\n", (int)e);
    return 0;
}

static long probe_exit(void *reserved)
{
    (void)reserved;
    unhook_syscalln(__NR_openat, before_openat, NULL);
    pr_info("prop-probe: exit\n");
    return 0;
}

KPM_INIT(probe_init);
KPM_EXIT(probe_exit);
