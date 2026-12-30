#pragma once

#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../common.h"

// 内存冲突检查方式的抽象接口：每种检查方式实现 Check。
// 返回 true 表示未发现冲突；返回 false 表示发现冲突，并将诊断追加到 details。
class MemConflictChecker {
public:
    virtual ~MemConflictChecker() = default;

    virtual bool Check(const std::vector<Flow>& flows,
                       std::vector<std::string>& details) const = 0;
};

// 检查方式注册表：按名称选择和实例化具体的 MemConflictChecker 实现。
class MemConflictCheckerRegistry {
public:
    using Factory = std::function<std::unique_ptr<MemConflictChecker>()>;

    static MemConflictCheckerRegistry& Instance();

    void Register(const std::string& name, Factory factory);
    const MemConflictChecker* Find(const std::string& name) const;

private:
    MemConflictCheckerRegistry() = default;

    std::map<std::string, Factory> factories_;
    mutable std::map<std::string, std::unique_ptr<MemConflictChecker>> instances_;
};

// 在各检查方式实现文件中定义静态对象完成自注册；同一实现可绑定多个别名。
class MemConflictCheckerRegistrar {
public:
    MemConflictCheckerRegistrar(std::initializer_list<const char*> names,
                                MemConflictCheckerRegistry::Factory factory);
};

inline constexpr const char* kDefaultMemConflictCheckerName = "default";

// 选择当前使用的内存冲突检查方式；后续可按配置/参数扩展为按名称选择。
const MemConflictChecker* SelectMemConflictChecker(
    const std::string& name = kDefaultMemConflictCheckerName);
