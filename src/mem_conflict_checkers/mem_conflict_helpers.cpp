#include "mem_conflict_helpers.h"

#include <algorithm>
#include <sstream>
#include <utility>

namespace mem_conflict {

namespace {

bool IsDataFlow(const Flow& flow) {
    return flow.task_type == "TRANS_MEM" || flow.task_type == "REDUCE";
}

}  // namespace

FlowIndex IndexFlows(const std::vector<Flow>& flows) {
    FlowIndex index;
    for (size_t i = 0; i < flows.size(); ++i) index.emplace(flows[i].flow_id, i);
    return index;
}

RankAccesses CollectRankAccesses(const std::vector<Flow>& flows) {
    // 归约会修改目标，因此即使两条流都执行 sum，也要检查目标写写冲突。
    // 阶段 3 已确认长度非零且区间终点不会溢出。
    RankAccesses by_rank;
    for (size_t i = 0; i < flows.size(); ++i) {
        const Flow& flow = flows[i];
        if (!IsDataFlow(flow)) continue;
        by_rank[flow.src_rank].push_back({flow.src_offset, flow.src_offset + flow.datasize, i, false});
        by_rank[flow.dst_rank].push_back({flow.dst_offset, flow.dst_offset + flow.datasize, i, true});
    }
    return by_rank;
}

std::string FormatConflictDetail(int rank, const MemoryAccess& current,
                                 const MemoryAccess& other,
                                 const std::vector<Flow>& flows) {
    std::ostringstream error;
    error << "E_MEM_CONFLICT rank=" << rank << " interval=[" << current.begin << ','
          << std::min(current.end, other.end) << ") flow_id=" << flows[other.flow].flow_id
          << " access=" << (other.write ? "WRITE" : "READ")
          << " flow_id=" << flows[current.flow].flow_id
          << " access=" << (current.write ? "WRITE" : "READ");
    return error.str();
}

}  // namespace mem_conflict
