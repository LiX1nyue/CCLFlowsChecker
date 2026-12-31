#include <cstdint>
#include <iostream>
#include <limits>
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

bool ParseUint64(const std::string& text, uint64_t& value) {
    if (text.empty()) return false;
    uint64_t result = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (result > (std::numeric_limits<uint64_t>::max() - digit) / 10) {
            return false;
        }
        result = result * 10 + digit;
    }
    value = result;
    return true;
}

bool ApplyBufferConfig(OpSpec& op, uint64_t buffer_size) {
    const uint64_t data_size = op.data_size;
    const uint64_t max = std::numeric_limits<uint64_t>::max();
    if (data_size == 0 || buffer_size == 0 || data_size == max ||
        buffer_size > max - data_size - 1) {
        std::cerr << "invalid logical buffer geometry: op=" << op.op
                  << " data_size=" << data_size
                  << " buffer_size=" << buffer_size << '\n';
        return false;
    }
    op.buffer_enabled = true;
    op.buffer_base = data_size + 1;
    op.buffer_size = buffer_size;
    return true;
}

}  // namespace

// 用法:
//   cclflows-check --input <input.json> --flows <flows.csv> [--output <report.txt>]
//   添加 --no-check-mem-conflict 可跳过阶段 4 的并发内存冲突检查；
//   添加 --enable-buffer 开启逻辑缓冲区，--buffer-size <bytes> 可选（默认等于 op 的 data_size）。

int main(int argc, char** argv) {
    std::string input_json;
    std::string flows_csv;
    std::string output_file = "-";
    bool check_mem_conflict = true;
    bool enable_buffer = false;
    bool buffer_size_set = false;
    uint64_t buffer_size = 0;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--no-check-mem-conflict") {
            check_mem_conflict = false;
        } else if (arg == "--enable-buffer") {
            enable_buffer = true;
        } else if (arg == "--buffer-size") {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << arg << '\n';
                return 2;
            }
            if (!ParseUint64(argv[++i], buffer_size) || buffer_size == 0) {
                std::cerr << "invalid --buffer-size value\n";
                return 2;
            }
            buffer_size_set = true;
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

    if (buffer_size_set && !enable_buffer) {
        std::cerr << "--buffer-size requires --enable-buffer\n";
        return 2;
    }

    std::vector<Flow> flows = io::ReadFlowsCsv(flows_csv);
    OpSpec op = ReadOpSpec(input_json, flows_csv);
    if (enable_buffer &&
        !ApplyBufferConfig(op, buffer_size_set ? buffer_size : op.data_size)) {
        return 2;
    }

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
