#include <string>
#include <utility>
#include <vector>

#include "checker.h"
#include "common.h"
#include "io.h"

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
    (void)input_json;

    std::vector<Flow> flows = io::ReadFlowsCsv(flows_csv);

    const std::vector<std::pair<std::string, bool (*)(const std::vector<Flow>&)>> gates = {
        {"CheckInputAndCsv", CheckInputAndCsv},
        {"CheckTaskGraph", CheckTaskGraph},
        {"CheckSingleFlow", CheckSingleFlow},
        {"CheckMemConflict", CheckMemConflict},
        {"SimulateSemantics", SimulateSemantics},
        {"CheckOutputContract", CheckOutputContract},
    };

    for (const auto& [name, gate] : gates) {
        if (!gate(flows)) {
            io::WriteResult(output_file, "FAIL", {"failed at " + name});
            return 1;
        }
    }

    io::WriteResult(output_file, "PASS");
    return 0;
}
