#include "io.h"

#include <cstdint>
#include <fstream>
#include <iostream>

namespace {

std::string Trim(const std::string& s) {
    size_t begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(begin, end - begin + 1);
}

std::vector<std::string> Split(const std::string& s, char delim) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t pos = s.find(delim, start);
        if (pos == std::string::npos) {
            parts.push_back(s.substr(start));
            break;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

int ParseInt(const std::string& s) {
    return s.empty() ? -1 : std::stoi(s);
}

uint64_t ParseUint(const std::string& s) {
    return s.empty() ? 0 : std::stoull(s);
}

std::vector<std::string> ParseIds(const std::string& s) {
    std::vector<std::string> ids;
    for (const std::string& id : Split(s, ';')) {
        std::string trimmed = Trim(id);
        if (!trimmed.empty()) ids.push_back(trimmed);
    }
    return ids;
}

}  // namespace

namespace io {

std::vector<Flow> ReadFlowsCsv(const std::string& path) {
    std::ifstream in(path);
    std::vector<Flow> flows;
    std::string line;

    std::getline(in, line);  // 跳过表头
    while (std::getline(in, line)) {
        if (Trim(line).empty()) continue;

        std::vector<std::string> cols = Split(line, ',');
        Flow flow;
        flow.flow_id = Trim(cols[0]);
        flow.task_type = Trim(cols[1]);
        flow.src_rank = ParseInt(Trim(cols[2]));
        flow.dst_rank = ParseInt(Trim(cols[3]));
        flow.src_offset = ParseUint(Trim(cols[4]));
        flow.dst_offset = ParseUint(Trim(cols[5]));
        flow.datasize = ParseUint(Trim(cols[6]));
        flow.deps = ParseIds(cols[7]);
        flow.children = ParseIds(cols[8]);
        if (cols.size() >= 11) {
            flow.src_global_rank = ParseInt(Trim(cols[9]));
            flow.dst_global_rank = ParseInt(Trim(cols[10]));
        }
        flows.push_back(flow);
    }
    return flows;
}

void WriteResult(const std::string& path,
                 const std::string& status,
                 const std::vector<std::string>& details) {
    std::ofstream file;
    std::ostream* out = &std::cout;
    if (path != "-") {
        file.open(path);
        out = &file;
    }

    *out << status << "\n";
    for (const std::string& detail : details) {
        *out << detail << "\n";
    }
}

}  // namespace io
