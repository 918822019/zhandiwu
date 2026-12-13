#include "input_bundle_codec.hpp"
#include "packet_format.hpp"

#include <bit>
#include <type_traits>

namespace bf::net {
namespace {

template <class Value>
// 基准字段存在时先写一位表示是否改变，没变就止步于此。没有基准时写出字段的全部位，包括负轴输入的符号表示。
bool WriteField(BitWriter& writer, Value value, const Value* previous) {
    using Unsigned = std::make_unsigned_t<Value>;
    if (previous != nullptr) {
        const bool changed = value != *previous;
        if (!writer.WriteBool(changed) || !changed) {
            return !writer.Overflow();
        }
    }
    return writer.WriteBits(std::bit_cast<Unsigned>(value), sizeof(Value) * 8);
}

template <class Value>
// 有基准且变动位为 0 时直接复用基准值，否则读完整字段。解码顺序必须与 WriteField 一致，否则后续字段会从错误位开始。
Value ReadField(BitReader& reader, const Value* previous) {
    if (previous != nullptr && !reader.ReadBool()) {
        return reader.Overflow() ? Value{} : *previous;
    }
    using Unsigned = std::make_unsigned_t<Value>;
    return std::bit_cast<Value>(Unsigned(reader.ReadBits(sizeof(Value) * 8)));
}

// 先完整写最新命令，较旧命令逐字段与紧邻的较新一条相比。两次操作相同的字段只占一个“没变”标志位，常见的持续按键因而比较省空间。
bool WriteCommand(BitWriter& writer, const NetInputCmd& cmd, const NetInputCmd* newer) {
    return WriteField(writer, cmd.view_interp_tick, newer == nullptr ? nullptr : &newer->view_interp_tick) &&
           WriteField(writer, cmd.yaw_q16, newer == nullptr ? nullptr : &newer->yaw_q16) &&
           WriteField(writer, cmd.pitch_q16, newer == nullptr ? nullptr : &newer->pitch_q16) &&
           WriteField(writer, cmd.move_forward_q7, newer == nullptr ? nullptr : &newer->move_forward_q7) &&
           WriteField(writer, cmd.move_right_q7, newer == nullptr ? nullptr : &newer->move_right_q7) &&
           WriteField(writer, cmd.view_interp_alpha_q8, newer == nullptr ? nullptr : &newer->view_interp_alpha_q8) &&
           WriteField(writer, cmd.button_mask, newer == nullptr ? nullptr : &newer->button_mask);
}

// 最新输入的字段全量读取，之前的步骤可按变动位继承紧邻的较新输入。tick 由包头与数组下标算得，reserved_pad 由接收端填零。
NetInputCmd ReadCommand(BitReader& reader, std::uint32_t tick, const NetInputCmd* newer) {
    return {
        .client_tick = tick,
        .view_interp_tick = ReadField<std::uint32_t>(reader, newer == nullptr ? nullptr : &newer->view_interp_tick),
        .yaw_q16 = ReadField<std::uint16_t>(reader, newer == nullptr ? nullptr : &newer->yaw_q16),
        .pitch_q16 = ReadField<std::uint16_t>(reader, newer == nullptr ? nullptr : &newer->pitch_q16),
        .move_forward_q7 = ReadField<std::int8_t>(reader, newer == nullptr ? nullptr : &newer->move_forward_q7),
        .move_right_q7 = ReadField<std::int8_t>(reader, newer == nullptr ? nullptr : &newer->move_right_q7),
        .view_interp_alpha_q8 = ReadField<std::uint8_t>(reader, newer == nullptr ? nullptr : &newer->view_interp_alpha_q8),
        .reserved_pad = 0,
        .button_mask = ReadField<std::uint16_t>(reader, newer == nullptr ? nullptr : &newer->button_mask)
    };
}

} // namespace

std::size_t EncodeInputBundle(const InputBundle& bundle, std::span<std::uint8_t> packet) {
    if (bundle.count == 0 || bundle.count > kInputRedundancy) {
        return 0;
    }
    // 只记录最新的 client_tick，其他步号由“最新步号减去下标”推得，所以必须拒绝不连续的输入序列。
    const auto latest = bundle.commands[0].client_tick;
    for (std::uint32_t i = 0; i < bundle.count; ++i) {
        if (bundle.commands[i].client_tick != latest - i || bundle.commands[i].reserved_pad != 0) {
            return 0;
        }
    }
    const auto body = detail::WritablePayload(packet);
    BitWriter writer(body.data(), body.size());
    if (!detail::WriteEnvelope(writer, WireMsgType::InputCmdBundle) ||
        !writer.WriteBits(bundle.last_recv_server_tick, 32) || !writer.WriteBits(latest, 32) ||
        !writer.WriteBits(bundle.count - 1u, 2)) {
        return 0;
    }
    for (std::size_t i = 0; i < bundle.count; ++i) {
        if (!WriteCommand(writer, bundle.commands[i], i == 0 ? nullptr : &bundle.commands[i - 1])) {
            return 0;
        }
    }
    return detail::FinishPacket(writer, packet);
}

// 先验证外层协议和校验值，再从最新步号向前还原至多三条输入。读越界、数量不合法、末尾有多余数据时，调用者原先的 out 不会被覆盖。
bool DecodeInputBundle(std::span<const std::uint8_t> packet, InputBundle& out) {
    BitReader reader(nullptr, 0);
    if (!detail::OpenPacket(packet, WireMsgType::InputCmdBundle, reader)) {
        return false;
    }
    InputBundle decoded{};
    decoded.last_recv_server_tick = std::uint32_t(reader.ReadBits(32));
    const auto latest = std::uint32_t(reader.ReadBits(32));
    decoded.count = std::uint8_t(reader.ReadBits(2) + 1);
    if (reader.Overflow() || decoded.count > kInputRedundancy) {
        return false;
    }
    for (std::uint32_t i = 0; i < decoded.count; ++i) {
        decoded.commands[i] = ReadCommand(reader, latest - i, i == 0 ? nullptr : &decoded.commands[i - 1]);
        if (reader.Overflow()) {
            return false;
        }
    }
    if (!detail::AtPacketEnd(reader)) {
        return false;
    }
    out = decoded;
    return true;
}

} // namespace bf::net
