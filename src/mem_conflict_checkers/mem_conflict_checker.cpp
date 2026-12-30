#include "mem_conflict_checker.h"

namespace mem_conflict {

namespace {

// 流数量超过该阈值时使用分块 bitset 策略；否则使用依赖闭包策略。
constexpr size_t kBitsetClosureThreshold = 4096;

}  // namespace

bool RunMemConflictCheck(const std::vector<Flow>& flows,
                         std::vector<std::string>& details) {
    if (flows.size() > kBitsetClosureThreshold) {
        return CheckBitsetClosure(flows, details);
    }
    return CheckDependencyClosure(flows, details);
}

}  // namespace mem_conflict
