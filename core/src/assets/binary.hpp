#pragma once

#include "bf_format/crc64.hpp"

// 保留旧调用方用的 sim 名字，字节读取和校验算法只在共享头里实现一次。
namespace sim {
using bf_format::AddCrc64Byte;
using bf_format::Crc64;
using bf_format::ReadLittle;
} // namespace sim
