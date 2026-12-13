#pragma once

#include "sim_ffi.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace bf::net {

// DLL 是运行时加载的动态库。宿主通过一组 C 函数指针使用核心，卸载库后这些函数地址和由旧库持有的对象都不能继续使用。
struct CoreDllApi {
    decltype(&sim_client_create) create = nullptr;
    decltype(&sim_client_create_with_map) create_with_map = nullptr;
    decltype(&sim_client_destroy) destroy = nullptr;
    decltype(&sim_client_ingest_snapshot) ingest_snapshot = nullptr;
    decltype(&sim_client_tick_and_interpolate) tick_and_interpolate = nullptr;
    decltype(&sim_client_set_render_options) set_render_options = nullptr;
    decltype(&sim_client_get_map_crc64) get_map_crc64 = nullptr;
    decltype(&sim_client_serialize_size) serialize_size = nullptr;
    decltype(&sim_client_serialize_memory) serialize_memory = nullptr;
    decltype(&sim_client_deserialize_memory) deserialize_memory = nullptr;
    decltype(&sim_client_load_animation) load_animation = nullptr;
    decltype(&sim_client_get_match_hud) get_match_hud = nullptr;
    decltype(&sim_client_ingest_tactical_snapshot) ingest_tactical = nullptr;
    // 旧的离线测试库没有这些扩展入口，使用前先检查对应指针是否为空。
    decltype(&sim_client_attach_network) attach_network = nullptr;
    decltype(&sim_client_attach_tactical_network) attach_tactical_network = nullptr;
    decltype(&sim_client_connect_udp) connect_udp = nullptr;
    decltype(&sim_client_local_slot) local_slot = nullptr;
    decltype(&sim_client_network_state) network_state = nullptr;
    decltype(&sim_client_load_weapons) load_weapons = nullptr;
    decltype(&sim_client_get_weapon_count) get_weapon_count = nullptr;
    decltype(&sim_client_get_weapon_info) get_weapon_info = nullptr;
    decltype(&sim_client_get_weapons_crc64) get_weapons_crc64 = nullptr;
    decltype(&sim_client_get_map_info) get_map_info = nullptr;
    decltype(&sim_client_get_ui_extras) get_ui_extras = nullptr;
    decltype(&sim_client_start_local_match) start_local_match = nullptr;
    decltype(&sim_client_reset_local_match) reset_local_match = nullptr;
};

struct CoreClientConfig {
    std::uint8_t local_slot = 0;
    SimCoordSystem coords = SIM_COORD_RH_YUP_METERS;
    std::span<const std::byte> map;
    std::span<const std::byte> anim;
    // 可选的 weapons.simwep 文件内容。构造时会复制，重载时无需再次读文件。
    std::span<const std::byte> weapons{};
};

enum class CoreReloadResult { NoChange, Reloaded, Failed };
enum class CoreDllError {
    None,
    SourceUnavailable,
    ShadowCopyFailed,
    SourceChangedDuringCopy,
    LoadFailed,
    MissingExport,
    CreateFailed,
    SerializeFailed,
    StateTooLarge,
    DeserializeFailed,
    NetworkSessionOwnedByImage
};

// Shadow-Copy（影子副本）让程序每次加载一份单独命名的 DLL。即使系统锁住了正在运行的副本，
// 编译器仍能更新原文件。宿主保留旧副本的路径，以便新版本启用失败时尝试回滚。
// 在客户端线程的两帧之间切换：保存进度 → 卸载旧副本 → 复制并核对原文件 → 加载新副本 → 恢复进度。
// 回滚也会重建实例，所以每次尝试后都要重新取得函数表、上下文和渲染数据，不能沿用先前的地址。
class CoreDllHotReloader {
public:
    static constexpr std::size_t kDefaultStateCapacity = 4 * 1024 * 1024;

    explicit CoreDllHotReloader(std::filesystem::path original, CoreClientConfig config = {},
                               std::size_t state_capacity = kDefaultStateCapacity);
    ~CoreDllHotReloader() = default;
    CoreDllHotReloader(const CoreDllHotReloader&) = delete;
    CoreDllHotReloader& operator=(const CoreDllHotReloader&) = delete;

    [[nodiscard]] bool Open();
    // 若在 Open 之后才拿到装备包，请在第一步模拟前调用这里，加载成功后宿主才会更新缓存。
    [[nodiscard]] bool LoadWeapons(std::span<const std::byte> weapons);
    // 在 Open 后、第一次联网模拟前挂接一次。宿主提供的回调和 user 对象必须比加载器活得更久。
    [[nodiscard]] bool AttachNetwork(const SimClientNetHooks& hooks, SimClientTacticalFetch fetch = nullptr);
    [[nodiscard]] bool ReloadNow();
    [[nodiscard]] CoreReloadResult ReloadIfChanged();

    // 以活动模拟上下文存在作为加载成功的判据，仅把 DLL 文件复制到磁盘还不能驱动角色。
    [[nodiscard]] bool IsLoaded() const noexcept { return active_.context != nullptr; }
    // 借出当前 DLL 的导出函数表。每次重载尝试后都应重新获取，以免通过旧地址调用已卸载的代码。
    [[nodiscard]] const CoreDllApi& Api() const noexcept { return active_.api; }
    // 返回当前代的模拟实例供宿主调用；重载或回滚都可能重建它，因此不要跨重载缓存这根指针。
    [[nodiscard]] SimClientRuntime* Context() const noexcept { return active_.context; }
    // 读取当前活动 DLL 副本的路径，方便测试核对加载的是哪一代文件；源 DLL 可由构建程序继续更新。
    [[nodiscard]] const std::filesystem::path& ShadowPath() const noexcept { return active_.dll; }
    // 读取上一次加载、轮询或重载操作记录的主错误，便于区分源文件缺失、导出缺失和状态恢复失败。
    [[nodiscard]] CoreDllError LastError() const noexcept { return last_error_; }
    // 新版激活失败后，旧版本可能也未能恢复。这个独立错误码用于检查回滚结果，保留最初失败原因。
    [[nodiscard]] CoreDllError LastRecoveryError() const noexcept { return recovery_error_; }

private:
    struct SourceStamp {
        std::int64_t write_time;
        std::uint32_t write_time_fraction;
        std::uintmax_t size;
        bool operator==(const SourceStamp&) const = default;
    };

    struct Image {
        Image() = default;
        ~Image();
        Image(const Image&) = delete;
        Image& operator=(const Image&) = delete;

        void Deactivate() noexcept;
        void Swap(Image& other) noexcept;

        std::filesystem::path dll;
        std::filesystem::path pdb;
        void* handle = nullptr;
        CoreDllApi api;
        SimClientRuntime* context = nullptr;
    };

    bool ReadStamp(SourceStamp& stamp) const;
    CoreDllError CaptureState();
    CoreDllError CopyShadow(Image& candidate) const;
    CoreDllError Activate(Image& image) const;
    bool Replace(const SourceStamp& stamp);
    void Recover() noexcept;

    std::filesystem::path original_;
    std::uint8_t local_slot_;
    SimCoordSystem coords_;
    SimClientNetHooks network_{};
    SimClientTacticalFetch tactical_fetch_ = nullptr;
    std::vector<std::byte> map_data_, anim_data_, weapon_data_;
    std::vector<std::byte> state_;
    std::size_t saved_size_ = 0;
    SourceStamp applied_stamp_{};
    CoreDllError last_error_ = CoreDllError::None;
    CoreDllError recovery_error_ = CoreDllError::None;
    Image active_;
};

} // namespace bf::net
