#pragma once

#include <map>
#include <string>
#include <vector>

namespace gaiji {

// profile.conf 是纯 key=value 文本，无第三方依赖。
// 约定：
//   prop.<name>=<value>       -> 属性层（L2/L1 共用）
//   build.<FIELD>=<value>     -> android.os.Build 静态字段（L3）
//   version.<FIELD>=<value>   -> android.os.Build$VERSION 静态字段（L3）
//   partition.<FIELD>=<value> -> android.os.Build$Partition 静态字段（L3）
//   java.<name>=<value>       -> System.props（http.agent / os.version）
//   settings.<namespace>.<k>=<v> -> 供 L1 脚本使用（本程序不消费）
//   app.packages=a,b,c        -> 只在这些进程生效（前缀匹配，空=全部）
//   app.close_after=0|1       -> 打完补丁后 DLCLOSE 自身
//   prop.remap_mode=anon|file -> L2 的 mmap 方式
struct Profile {
    std::map<std::string, std::string> props;
    std::map<std::string, std::string> build;
    std::map<std::string, std::string> version;
    std::map<std::string, std::string> partition;
    std::map<std::string, std::string> java;
    std::map<std::string, std::string> settings;
    std::vector<std::string> packages;
    bool close_after = false;
    bool remap_file = false;
    std::map<std::string, std::string> raw;

    bool empty() const { return props.empty() && build.empty() && java.empty(); }

    // 解析整份文本；返回成功解析的条目数
    size_t parse(const std::string &text);

    bool matchesProcess(const std::string &proc_name) const;
    std::string get(const std::string &key, const std::string &def = "") const;
};

} // namespace gaiji
