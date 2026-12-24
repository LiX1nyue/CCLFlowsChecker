#include <string>
#include <utility>
#include <vector>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include "checker.h"
#include "common.h"
#include "io.h"

namespace {

OpSpec ReadOpSpec(const std::string& path, const std::string& flows_path) {
    boost::property_tree::ptree input;
    boost::property_tree::read_json(path, input);
    std::vector<OpSpec> ops;
    for (const auto& entry : input.get_child("ops")) {
        OpSpec op;
        op.op = entry.second.get<std::string>("op");
        op.reduce_op = entry.second.get<std::string>("reduce_op", "");
        op.data_type = entry.second.get<std::string>("data_type", "");
        op.data_size = entry.second.get<uint64_t>("data_size");
        for (const auto& rank : entry.second.get_child("rankIds")) {
            op.rank_ids.push_back(rank.second.get_value<int>());
        }
        ops.push_back(std::move(op));
    }

    const size_t marker = flows_path.find("op_");
    if (marker == std::string::npos) return ops.front();
    const size_t begin = marker + 3;
    const size_t end = flows_path.find('_', begin);
    return ops.at(std::stoul(flows_path.substr(begin, end - begin)));
}

}  // namespace

// 用法:
//   cclflows-check --input <input.json> --flows <flows.csv> [--output <report.txt>]
//   添加 --no-check-mem-conflict 可跳过阶段 4 的并发内存冲突检查。

int main(int argc, char** argv) {
    std::string input_json;
    std::string flows_csv;
    std::string output_file = "-";
    bool check_mem_conflict = true;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--no-check-mem-conflict") {
            check_mem_conflict = false;
        } else if ((arg == "-i" || arg == "--input") && i + 1 < argc) {
            input_json = argv[i + 1];
            ++i;
        } else if ((arg == "-f" || arg == "--flows") && i + 1 < argc) {
            flows_csv = argv[i + 1];
            ++i;
        } else if ((arg == "-o" || arg == "--output") && i + 1 < argc) {
            output_file = argv[i + 1];
            ++i;
        }
    }
    std::vector<Flow> flows = io::ReadFlowsCsv(flows_csv);
    const OpSpec op = ReadOpSpec(input_json, flows_csv);

    if (!CheckInputAndCsv(flows)) {
        io::WriteResult(output_file, "FAIL", {"failed at CheckInputAndCsv"});
        return 1;
    }
    if (!CheckTaskGraph(flows)) {
        io::WriteResult(output_file, "FAIL", {"E_DAG_CYCLE"});
        return 1;
    }

    std::vector<std::string> details;
    if (!CheckSingleFlow(flows, op, details)) {
        io::WriteResult(output_file, "FAIL", details);
        return 1;
    }
    if (check_mem_conflict && !CheckMemConflict(flows, details)) {
        io::WriteResult(output_file, "FAIL", details);
        return 1;
    }
    SemanticMemory memory;
    if (!SimulateSemantics(flows, op, memory) ||
        !CheckOutputContract(memory, op, details)) {
        io::WriteResult(output_file, "FAIL", details);
        return 1;
    }

    details.push_back("op=" + op.op + " output contract matched");
    io::WriteResult(output_file, "PASS", details);
    return 0;
}
