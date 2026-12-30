#include "mem_conflict_checker.h"

#include <utility>

MemConflictCheckerRegistry& MemConflictCheckerRegistry::Instance() {
    static MemConflictCheckerRegistry registry;
    return registry;
}

void MemConflictCheckerRegistry::Register(const std::string& name, Factory factory) {
    factories_.emplace(name, std::move(factory));
}

const MemConflictChecker* MemConflictCheckerRegistry::Find(const std::string& name) const {
    const auto factory = factories_.find(name);
    if (factory == factories_.end()) return nullptr;
    auto instance = instances_.find(name);
    if (instance == instances_.end()) {
        instance = instances_.emplace(name, factory->second()).first;
    }
    return instance->second.get();
}

MemConflictCheckerRegistrar::MemConflictCheckerRegistrar(
    std::initializer_list<const char*> names, MemConflictCheckerRegistry::Factory factory) {
    for (const char* name : names) {
        MemConflictCheckerRegistry::Instance().Register(name, factory);
    }
}

const MemConflictChecker* SelectMemConflictChecker(const std::string& name) {
    return MemConflictCheckerRegistry::Instance().Find(name);
}
