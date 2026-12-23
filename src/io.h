#pragma once

#include <string>
#include <vector>

#include "common.h"

namespace io {

// 读取 flows CSV，返回所有流。
std::vector<Flow> ReadFlowsCsv(const std::string& path);

// 输出判断结果：第一行为状态（PASS/FAIL/UNSUPPORTED），其后为诊断明细。
// path 为 "-" 时输出到标准输出。
void WriteResult(const std::string& path,
                 const std::string& status,
                 const std::vector<std::string>& details = {});

}  // namespace io
