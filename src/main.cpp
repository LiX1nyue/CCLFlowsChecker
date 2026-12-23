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
//   cclflows-check --input <input.json> --flows <flows.csv> --output <report.txt>

int main(int argc, char** argv) {
    std::string input_json;
    std::string flows_csv;
    std::string output_file = "-";

    for (int i = 1; i + 1 < argc; i += 2) {
        std::string arg = argv[i];
        if (arg == "-i" || arg == "--input") {
            input_json = argv[i + 1];
        } else if (arg == "-f" || arg == "--flows") {
            flows_csv = argv[i + 1];
        } else if (arg == "-o" || arg == "--output") {
            output_file = argv[i + 1];
        }
    }
    std::vector<Flow> flows = io::ReadFlowsCsv(flows_csv);
    const OpSpec op = ReadOpSpec(input_json, flows_csv);

    const std::vector<std::pair<std::string, bool (*)(const std::vector<Flow>&)>> gates = {
        {"CheckInputAndCsv", CheckInputAndCsv},
        {"CheckTaskGraph", CheckTaskGraph},
        {"CheckSingleFlow", CheckSingleFlow},
        {"CheckMemConflict", CheckMemConflict},
    };

    for (const auto& [name, gate] : gates) {
        if (!gate(flows)) {
            io::WriteResult(output_file, "FAIL", {"failed at " + name});
            return 1;
        }
    }

    std::vector<std::string> details;
    SemanticMemory memory;
    if (!SimulateSemantics(flows, op, memory) ||
        !CheckOutputContract(memory, op, details)) {
        io::WriteResult(output_file, "FAIL", details);
        return 1;
    }

    io::WriteResult(output_file, "PASS", {"op=" + op.op + " output contract matched"});
    return 0;
}
