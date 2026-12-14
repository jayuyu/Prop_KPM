package com.gaiji.layout;

import android.os.Build;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.ArrayList;
import java.util.List;

public class Main {
    public static void main(String[] args) {
        try {
            Class<?> vm = Class.forName("dalvik.system.VMRuntime");
            Method get = vm.getDeclaredMethod("getRuntime");
            get.setAccessible(true);
            Object rt = get.invoke(null);
            Method ex = vm.getDeclaredMethod("setHiddenApiExemptions", String[].class);
            ex.setAccessible(true);
            ex.invoke(rt, (Object) new String[]{"L"});
        } catch (Throwable ignored) {
        }
        System.out.println("# ART static field layout (getDeclaredFields = dex field order)");
        System.out.println("SDK " + Build.VERSION.SDK_INT);
        dump(Build.class, "Build");
        dump(Build.VERSION.class, "VERSION");
    }

    static void dump(Class<?> c, String cls) {
        List<String[]> refs = new ArrayList<>(), longs = new ArrayList<>(), ints = new ArrayList<>();
        List<String[]> shorts = new ArrayList<>(), bools = new ArrayList<>();
        for (Field f : c.getDeclaredFields()) {
            if (!Modifier.isStatic(f.getModifiers())) continue;
            String kind = "ref";
            try {
                f.setAccessible(true);
                Object v = f.get(null);
                if (v instanceof Long || v instanceof Double) kind = "long";
                else if (v instanceof Integer || v instanceof Float) kind = "int";
                else if (v instanceof Short || v instanceof Character) kind = "short";
                else if (v instanceof Boolean || v instanceof Byte) kind = "bool";
            } catch (Throwable ignored) {
            }
            String[] e = new String[]{f.getName(), kind};
            if (kind.equals("long")) longs.add(e);
            else if (kind.equals("int")) ints.add(e);
            else if (kind.equals("short")) shorts.add(e);
            else if (kind.equals("bool")) bools.add(e);
            else refs.add(e);
        }
        int off = 0;
        for (String[] e : refs) { emit(cls, e[0], "ref", off); off += 4; }
        off = (off + 7) & ~7;
        for (String[] e : longs) { emit(cls, e[0], "long", off); off += 8; }
        for (String[] e : ints) { emit(cls, e[0], "int", off); off += 4; }
        off = (off + 1) & ~1;
        for (String[] e : shorts) { emit(cls, e[0], "short", off); off += 2; }
        for (String[] e : bools) { emit(cls, e[0], "bool", off); off += 1; }
    }

    static void emit(String cls, String name, String kind, int off) {
        System.out.println("FIELD " + cls + " " + name + " " + kind + " " + off);
    }
}
