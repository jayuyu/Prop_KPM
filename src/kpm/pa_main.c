// pa_main.c —— KPM 入口、ctl0 命令、卸载
#include "prop_area.h"

#define RESOLVE(var, name)                                  \
    do {                                                    \
        var = (void *)k_lookup(name);                       \
        if (!var) {                                         \
            pr_err("proparea: resolve %s failed\n", name);  \
            return -1;                                      \
        }                                                   \
    } while (0)

static bool g_hooks;
static int install_hooks(void);

static long ctl0(const char *args, char *__user out_msg, int outlen)
{
    (void)out_msg;
    (void)outlen;
    if (!args) return -1;

    if (!strcmp(args, "reload")) {
        int hr = install_hooks();   /* 配置坏掉时 init 可能早退，这里兜底重装 */
        free_images();
        build_reset();
        load_conf();
        /* ctx 只是预构建快路径，没写 ctx 也能按需现造；整机模式不需要 package/uid。
         * 以前这里要求 g_nuids>0 && g_nctx>0，导致「清空勾选 + 整机」或
         * 「不写 ctx」保存后模块直接 ready=0（看起来像没生效）。 */
        g_ready = (hr == 0 && g_nkeys > 0 && (g_scope_all || g_nuids > 0));
        if (g_ready) {
            if (g_scope_all) {
                int n = patch_real_areas();
                pr_info("proparea: patch_real_areas -> %d area(s)\n", n);
            } else {
                restore_real_areas();
            }
        }
        pr_info("proparea: reloaded ready=%d hooks=%d scope=%s uids=%d ctx=%d keys=%d\n",
                (int)g_ready, (int)g_hooks, g_scope_all ? "all" : "app",
                g_nuids, g_nctx, g_nkeys);
        return 0;
    }

    if (!strcmp(args, "scan") || !strcmp(args, "patch")) {
        int do_write = (args[0] == 'p');
        int i, hits = 0;
        unsigned long total = 0;
        void *pidp;
        struct task_struct *t;

        if (g_scan_pid <= 0 || g_nranges <= 0) {
            pr_err("proparea: no pid/range in conf\n");
            return -1;
        }
        if (!p_find_get_pid || !p_get_pid_task || !p_put_task_struct) return -1;
        pidp = p_find_get_pid(g_scan_pid);
        if (!pidp) { pr_err("proparea: pid %d not found\n", g_scan_pid); return -1; }
        t = p_get_pid_task(pidp, 0);
        if (!t) { pr_err("proparea: no task %d\n", g_scan_pid); return -1; }
        for (i = 0; i < g_nranges && hits < 8 && total < (160UL << 20); i++)
            hits += scan_range(t, g_ranges[i][0], g_ranges[i][1],
                               "Pixel 6", 7, do_write, "Pixel X", &total);
        p_put_task_struct(t);
        pr_info("proparea: %s pid=%d ranges=%d hits=%d total=%lu\n",
                do_write ? "patch" : "scan", g_scan_pid, g_nranges, hits, total);
        return 0;
    }

    if (!strncmp(args, "dump ", 5)) {
        unsigned long a = 0, n = 0;
        char *q = (char *)args + 5;
        int d;
        while (*q && (d = hexval(*q)) >= 0) { a = a * 16 + (unsigned long)d; q++; }
        while (*q == ' ') q++;
        { unsigned long v = 0; while (*q >= '0' && *q <= '9') { v = v * 10 + (unsigned long)(*q - '0'); q++; } n = v; }
        if (!a || n == 0 || n > 256) return -1;
        {
            char *buf = p_vmalloc(n);
            void *pidp;
            struct task_struct *t;
            if (!buf) return -1;
            if (g_scan_pid <= 0) { p_vfree(buf); return -1; }
            pidp = p_find_get_pid(g_scan_pid);
            if (!pidp) { p_vfree(buf); return -1; }
            t = p_get_pid_task(pidp, 0);
            if (!t) { p_vfree(buf); return -1; }
            if (p_access_process_vm(t, a, buf, (int)n, 0) == (int)n)
                pr_info("proparea: dump %lx: %*ph\n", a, (int)n, buf);
            else
                pr_err("proparea: dump read failed @%lx\n", a);
            p_put_task_struct(t);
            p_vfree(buf);
        }
        return 0;
    }

    if (!strncmp(args, "poke ", 5)) {
        unsigned long a = 0;
        unsigned char bytes[64];
        int n = 0, hi, lo;
        char *q = (char *)args + 5;
        int d;
        while (*q && (d = hexval(*q)) >= 0) { a = a * 16 + (unsigned long)d; q++; }
        while (*q == ' ') q++;
        while (q[0] && q[1] && n < (int)sizeof(bytes)) {
            hi = hexval(q[0]); lo = hexval(q[1]);
            if (hi < 0 || lo < 0) break;
            bytes[n++] = (unsigned char)((hi << 4) | lo);
            q += 2;
        }
        if (!a || !n || g_scan_pid <= 0) return -1;
        {
            void *pidp = p_find_get_pid(g_scan_pid);
            struct task_struct *t;
            if (!pidp) return -1;
            t = p_get_pid_task(pidp, 0);
            if (!t) return -1;
            if (p_access_process_vm(t, a, bytes, n, 0x9) == n)
                pr_info("proparea: poke %lx %d bytes ok\n", a, n);
            else
                pr_err("proparea: poke %lx failed\n", a);
            p_put_task_struct(t);
        }
        return 0;
    }

    if (!strcmp(args, "sync")) {
        int i, ok = 0;
        void *pidp;
        struct task_struct *t;
        if (!g_buildmem) {
            pr_info("proparea: sync skipped (buildmem=0, 属性层不受影响)\n");
            return 0;
        }
        if (g_scan_pid <= 0) return -1;
        pidp = p_find_get_pid(g_scan_pid);
        if (!pidp) return -1;
        t = p_get_pid_task(pidp, 0);
        if (!t) return -1;
        build_anchor(t);           /* 先给 Build / Build.VERSION 定静态区锚点 */
        /* 两遍：第一遍顺便把长值的槽学成锚点，第二遍短值（"13"/"REL"）才定得准 */
        for (i = 0; i < g_nbuild; i++) {
            if (!g_build[i].name[0] || !g_build[i].to[0]) continue;
            sync_one(t, &g_build[i]);
        }
        for (i = 0; i < g_nbuild; i++) {
            if (!g_build[i].name[0] || !g_build[i].to[0]) continue;
            ok += sync_one(t, &g_build[i]);
        }
        p_put_task_struct(t);
        pr_info("proparea: sync applied=%d\n", ok);
        return 0;
    }

    if (!strcmp(args, "build")) {
        int i, ok = 0;
        unsigned long total = 0;
        void *pidp;
        struct task_struct *t;
        if (!g_buildmem) {
            pr_info("proparea: build patch disabled (buildmem=0)\n");
            return 0;
        }
        if (g_scan_pid <= 0 || g_nranges <= 0) return -1;
        pidp = p_find_get_pid(g_scan_pid);
        if (!pidp) return -1;
        t = p_get_pid_task(pidp, 0);
        if (!t) return -1;
        for (i = 0; i < g_nbuild; i++) {
            if (!g_build[i].from[0] || !g_build[i].to[0]) continue;
            ok += build_apply(t, &g_build[i]);
        }
        p_put_task_struct(t);
        pr_info("proparea: build applied=%d total=%lu\n", ok, total);
        return 0;
    }

    if (!strcmp(args, "disable")) {
        g_ready = false;
        restore_real_areas();
        pr_info("proparea: disabled (hooks stay, pass-through)\n");
        return 0;
    }

    if (!strcmp(args, "slots")) {
        void *pidp;
        struct task_struct *t;
        unsigned long base, a;
        char s[80];
        int off;
        if (g_scan_pid <= 0) return -1;
        pidp = p_find_get_pid(g_scan_pid);
        if (!pidp) return -1;
        t = p_get_pid_task(pidp, 0);
        if (!t) return -1;
        if (!build_anchor(t) || !g_slot_base) {
            pr_err("proparea: slots no anchor pid=%d\n", g_scan_pid);
            p_put_task_struct(t);
            return -1;
        }
        base = g_slot_base;
        pr_info("proparea: slots base=%lx pid=%d\n", base, g_scan_pid);
        for (off = -0x100; off <= 0x100; off += 4) {
            unsigned int w;
            a = base + off;
            w = rd32(t, a);
            if (w == 0) {
                pr_info("proparea: slot %+d @%lx = 0\n", off, a);
            } else if (read_str_obj(t, (unsigned long)w, s, sizeof(s)) == 0) {
                pr_info("proparea: slot %+d @%lx -> %x \"%s\"\n", off, a, w, s);
            } else {
                pr_info("proparea: slot %+d @%lx = %x\n", off, a, w);
            }
        }
        p_put_task_struct(t);
        return 0;
    }

    if (!strcmp(args, "vslots")) {
        void *pidp;
        struct task_struct *t;
        unsigned long base, a;
        char s[80];
        int off;
        if (g_scan_pid <= 0) return -1;
        pidp = p_find_get_pid(g_scan_pid);
        if (!pidp) return -1;
        t = p_get_pid_task(pidp, 0);
        if (!t) return -1;
        if (!build_anchor(t) || !g_slot_ver) {
            pr_err("proparea: vslots no anchor pid=%d\n", g_scan_pid);
            p_put_task_struct(t);
            return -1;
        }
        base = g_slot_ver;
        pr_info("proparea: vslots base=%lx pid=%d\n", base, g_scan_pid);
        for (off = -0x40; off <= 0x40; off += 4) {
            unsigned int w;
            a = base + off;
            w = rd32(t, a);
            if (w == 0)
                pr_info("proparea: vslot %+d @%lx = 0\n", off, a);
            else if (read_str_obj(t, (unsigned long)w, s, sizeof(s)) == 0)
                pr_info("proparea: vslot %+d @%lx -> %x \"%s\"\n", off, a, w, s);
            else
                pr_info("proparea: vslot %+d @%lx = %x\n", off, a, w);
        }
        p_put_task_struct(t);
        return 0;
    }

    if (!strcmp(args, "arrs")) {
        void *pidp;
        struct task_struct *t;
        unsigned long base, slot;
        int idxs[3] = {20, 21, 22};
        int i, k;
        if (g_scan_pid <= 0) return -1;
        pidp = p_find_get_pid(g_scan_pid);
        if (!pidp) return -1;
        t = p_get_pid_task(pidp, 0);
        if (!t) return -1;
        if (!build_anchor(t) || !g_slot_base) {
            pr_err("proparea: arrs no anchor\n");
            p_put_task_struct(t);
            return -1;
        }
        base = g_slot_base;
        for (i = 0; i < 3; i++) {
            unsigned int arr;
            char s[64];
            slot = base + (unsigned long)((long)(idxs[i] - 12) * 4L);
            arr = rd32(t, slot);
            pr_info("proparea: arr idx=%d slot=%lx arr=%x words: %x %x %x %x %x %x %x %x\n",
                    idxs[i], slot, arr, rd32(t, arr), rd32(t, arr + 4), rd32(t, arr + 8),
                    rd32(t, arr + 12), rd32(t, arr + 16), rd32(t, arr + 20),
                    rd32(t, arr + 24), rd32(t, arr + 28));
            for (k = 0; k < 4; k++) {
                unsigned int e = rd32(t, arr + 12 + (unsigned long)k * 4);
                if (e && read_str_obj(t, (unsigned long)e, s, sizeof(s)) == 0)
                    pr_info("proparea: arr[%d] e=%x \"%s\"\n", k, e, s);
                else
                    pr_info("proparea: arr[%d] e=%x\n", k, e);
            }
        }
        p_put_task_struct(t);
        return 0;
    }

    if (!strcmp(args, "status")) {
        pr_info("proparea: ready=%d hooks=%d scope=%s uids=%d keys=%d ctx=%d\n",
                (int)g_ready, (int)g_hooks, g_scope_all ? "all" : "app",
                g_nuids, g_nkeys, g_nctx);
        return 0;
    }

    return -1;
}

static bool g_hooks;

// 安装 hook（与配置无关，只装一次；配置坏了也要装，否则 reload 永远救不回来）
static int install_hooks(void)
{
    hook_err_t e1, e2, e4 = 0;

    if (g_hooks) return 0;

#if USE_REPLACE_FD
    e1 = hook_syscalln(__NR_openat, 4, 0, after_openat, 0);
    e2 = hook_syscalln(__NR_readlinkat, 4, before_readlinkat, 0, 0);
#else
    e1 = hook_syscalln(__NR_openat, 4, before_openat, 0, 0);
    e2 = 0;
#endif
    if (e1) { pr_err("proparea: hook openat failed %d\n", (int)e1); return -1; }

    /* 更早的触发点：进程切 uid / 改 comm 时就把继承的属性区 VMA 换掉 */
    {
        hook_err_t e3 = hook_syscalln(__NR_setresuid, 3, 0, after_priv_change, 0);
        hook_err_t e5 = hook_syscalln(__NR_setuid, 1, 0, after_priv_change, 0);
        hook_err_t e6 = hook_syscalln(__NR_prctl, 5, 0, after_priv_change, 0);
        hook_err_t e7 = hook_syscalln(__NR_clone, 5, 0, after_clone, 0);
        pr_info("proparea: hooks priv setresuid=%d setuid=%d prctl=%d clone=%d\n",
                (int)e3, (int)e5, (int)e6, (int)e7);
    }

    g_d_path = (void *)k_lookup("d_path");
    if (g_d_path) {
        e4 = hook(g_d_path, (void *)my_d_path, (void **)&orig_d_path);
        pr_info("proparea: hook d_path=%d\n", (int)e4);
    }
    pr_info("proparea: hooks openat=%d readlinkat=%d d_path=%d\n",
            (int)e1, (int)e2, (int)e4);
    g_hooks = true;
    return 0;
}

static long proparea_init(const char *args, const char *event, void *reserved)
{
    (void)args;
    (void)event;
    (void)reserved;

    k_lookup = kallsyms_lookup_name;
    if (!k_lookup) { pr_err("proparea: no kallsyms_lookup_name\n"); return 0; }

    RESOLVE(p_filp_open, "filp_open");
    RESOLVE(p_filp_close, "filp_close");
    RESOLVE(p_kernel_read, "kernel_read");
    RESOLVE(p_kernel_write, "kernel_write");
    RESOLVE(p_vmalloc, "vmalloc");
    RESOLVE(p_vfree, "vfree");
    RESOLVE(p_shmem_file_setup, "shmem_file_setup");
    RESOLVE(p_get_unused_fd_flags, "get_unused_fd_flags");
    RESOLVE(p_fd_install, "fd_install");
    RESOLVE(p_fput, "fput");
    RESOLVE(p_replace_fd, "replace_fd");
    RESOLVE(p_fget, "fget");
    RESOLVE(p_access_process_vm, "access_process_vm");
    RESOLVE(p_find_get_pid, "find_get_pid");
    RESOLVE(p_get_pid_task, "get_pid_task");
    RESOLVE(p_put_task_struct, "put_task_struct");
    RESOLVE(p_vm_mmap, "vm_mmap");
    RESOLVE(p_find_vma, "find_vma");
    RESOLVE(p_down_read, "down_read");
    RESOLVE(p_up_read, "up_read");
    RESOLVE(p_down_write, "down_write");
    RESOLVE(p_up_write, "up_write");
    RESOLVE(p_do_mmap, "do_mmap");

    /* 可选：优先 ktime_get_ns，其次 jiffies（本机 5.10 只有后者）；都没有就只靠 serial */
    p_ktime_get_ns = (void *)k_lookup("ktime_get_ns");
    p_jiffies = (unsigned long *)k_lookup("jiffies");
    pr_info("proparea: clock ktime_ns=%lx jiffies=%lx\n",
            (unsigned long)p_ktime_get_ns, (unsigned long)p_jiffies);

    if (install_hooks() != 0) return 0;

    load_conf();
    g_ready = (g_nkeys > 0 && (g_scope_all || g_nuids > 0));
    if (g_ready && g_scope_all) {
        int n = patch_real_areas();
        pr_info("proparea: init patch_real_areas -> %d area(s)\n", n);
    }
    if (!g_ready)
        pr_err("proparea: config incomplete (scope=%s uids=%d ctx=%d keys=%d), hooks ready but idle\n",
               g_scope_all ? "all" : "app", g_nuids, g_nctx, g_nkeys);
    pr_info("proparea: ready=%d scope=%s uids=%d ctx=%d keys=%d\n",
            (int)g_ready, g_scope_all ? "all" : "app", g_nuids, g_nctx, g_nkeys);
    return 0;
}

static long proparea_exit(void *reserved)
{
    (void)reserved;
    g_ready = false;
    if (!g_hooks) { free_images(); pr_info("proparea: unloaded (no hooks)\n"); return 0; }
#if USE_REPLACE_FD
    unhook_syscalln(__NR_openat, 0, after_openat);
    unhook_syscalln(__NR_readlinkat, before_readlinkat, 0);
    unhook_syscalln(__NR_setresuid, 0, after_priv_change);
    unhook_syscalln(__NR_setuid, 0, after_priv_change);
    unhook_syscalln(__NR_prctl, 0, after_priv_change);
    unhook_syscalln(__NR_clone, 0, after_clone);
    restore_real_areas();
#else
    unhook_syscalln(__NR_openat, before_openat, 0);
#endif
    g_hooks = false;
    if (g_d_path) unhook(g_d_path);
    free_images();
    pr_info("proparea: unloaded\n");
    return 0;
}

KPM_NAME("kpm-proparea");
KPM_VERSION("0.6.0");
KPM_LICENSE("GPL v2");
KPM_AUTHOR("you");
KPM_DESCRIPTION("per-package system property area virtualization");

KPM_INIT(proparea_init);
KPM_CTL0(ctl0);
KPM_EXIT(proparea_exit);
