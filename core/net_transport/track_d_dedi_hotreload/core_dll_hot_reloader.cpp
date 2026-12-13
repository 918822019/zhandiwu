#include "core_dll_hot_reloader.hpp"

#include <atomic>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace bf::net {
namespace {

namespace fs = std::filesystem;

// 把进程号和本进程递增序号拼成副本标识。多个查看器加载同一个原库时，各自的文件名不会因从第一版开始计数而相同。
std::uint64_t NextGeneration() noexcept {
    static std::atomic<std::uint32_t> sequence{0};
#ifdef _WIN32
    const auto process = GetCurrentProcessId();
#else
    const auto process = getpid();
#endif
    return (static_cast<std::uint64_t>(process) << 32) | ++sequence;
}

// 通过操作系统加载磁盘副本，返回后续按名称找函数所需的模块句柄。Windows 给依赖搜索指定目录，类 Unix 平台在加载时解析符号。
void* LoadShadow(const fs::path& path) noexcept {
#ifdef _WIN32
    return LoadLibraryExW(path.c_str(), nullptr,
                         LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#else
    return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
}

// 只有旧上下文先用旧库的 destroy 销毁后才可卸载模块。卸载使整张旧函数表失效，之后不能再经旧地址调用。
void UnloadShadow(void* handle) noexcept {
#ifdef _WIN32
    FreeLibrary(static_cast<HMODULE>(handle));
#else
    dlclose(handle);
#endif
}

template<class Function>
// 在指定模块按 C 接口名字查找入口，填入对应类型的函数指针。查不到则置空，是否为致命错误由 BindApi 根据该功能决定。
bool Bind(void* handle, const char* name, Function& function) noexcept {
#ifdef _WIN32
    const auto symbol = GetProcAddress(static_cast<HMODULE>(handle), name);
#else
    const auto symbol = dlsym(handle, name);
#endif
    function = reinterpret_cast<Function>(symbol);
    return function != nullptr;
}

// 先尝试解析战术、联网等扩展，允许旧测试库缺少它们。最后逐个检查创建、推进、销毁和存档等必需入口，缺少一个就不能启用新库。
bool BindApi(void* handle, CoreDllApi& api) noexcept {
    Bind(handle, "sim_client_load_animation", api.load_animation);
    Bind(handle, "sim_client_get_match_hud", api.get_match_hud);
    Bind(handle, "sim_client_ingest_tactical_snapshot", api.ingest_tactical);
    Bind(handle, "sim_client_attach_network", api.attach_network);
    Bind(handle, "sim_client_attach_tactical_network", api.attach_tactical_network);
    Bind(handle, "sim_client_connect_udp", api.connect_udp);
    Bind(handle, "sim_client_local_slot", api.local_slot);
    Bind(handle, "sim_client_network_state", api.network_state);
    Bind(handle, "sim_client_load_weapons", api.load_weapons);
    Bind(handle, "sim_client_get_weapon_count", api.get_weapon_count);
    Bind(handle, "sim_client_get_weapon_info", api.get_weapon_info);
    Bind(handle, "sim_client_get_weapons_crc64", api.get_weapons_crc64);
    Bind(handle, "sim_client_get_map_info", api.get_map_info);
    Bind(handle, "sim_client_get_ui_extras", api.get_ui_extras);
    Bind(handle, "sim_client_start_local_match", api.start_local_match);
    Bind(handle, "sim_client_reset_local_match", api.reset_local_match);
    return Bind(handle, "sim_client_create", api.create) &&
           Bind(handle, "sim_client_create_with_map", api.create_with_map) &&
           Bind(handle, "sim_client_destroy", api.destroy) &&
           Bind(handle, "sim_client_ingest_snapshot", api.ingest_snapshot) &&
           Bind(handle, "sim_client_tick_and_interpolate", api.tick_and_interpolate) &&
           Bind(handle, "sim_client_set_render_options", api.set_render_options) &&
           Bind(handle, "sim_client_get_map_crc64", api.get_map_crc64) &&
           Bind(handle, "sim_client_serialize_size", api.serialize_size) &&
           Bind(handle, "sim_client_serialize_memory", api.serialize_memory) &&
           Bind(handle, "sim_client_deserialize_memory", api.deserialize_memory);
}

// 初次连接、热重载和回滚都用同一套挂接规则。区分入口缺失与调用失败，方便定位出错阶段。
CoreDllError AttachHostNetwork(const CoreDllApi& api, SimClientRuntime* context,
                               const SimClientNetHooks& hooks, SimClientTacticalFetch fetch) {
    if (!api.attach_network || !api.local_slot || (fetch && !api.attach_tactical_network)) {
        return CoreDllError::MissingExport;
    }
    const bool attached = fetch ? api.attach_tactical_network(context, &hooks, fetch)
                                : api.attach_network(context, &hooks);
    return attached ? CoreDllError::None : CoreDllError::CreateFailed;
}

} // namespace

// 构造时复制地图、动画和装备包，预留固定容量的状态缓冲。调用者原来的数组可以释放，打开、重载和回滚都使用宿主副本。
CoreDllHotReloader::CoreDllHotReloader(fs::path original, CoreClientConfig config,
                                     std::size_t state_capacity)
    : original_(fs::absolute(original)), local_slot_(config.local_slot), coords_(config.coords),
      state_(state_capacity) {
    if (!config.map.empty()) map_data_.assign(config.map.begin(), config.map.end());
    if (!config.anim.empty()) anim_data_.assign(config.anim.begin(), config.anim.end());
    if (!config.weapons.empty()) weapon_data_.assign(config.weapons.begin(), config.weapons.end());
}

// Image 拥有这一代副本。离开作用域后先卸载动态库，再删除这一代的符号文件和库文件；不会删除供编译器下次覆盖的原库。
CoreDllHotReloader::Image::~Image() {
    Deactivate();
    std::error_code ignored;
    if (!pdb.empty()) {
        fs::remove(pdb, ignored);
    }
    if (!dll.empty()) {
        fs::remove(dll, ignored);
    }
}

// 先让创建该实例的动态库销毁上下文，再释放模块句柄并清空函数表。保留副本路径，使切换失败时仍有机会重新载入同一版。
void CoreDllHotReloader::Image::Deactivate() noexcept {
    if (context) {
        api.destroy(context);
        context = nullptr;
    }
    if (handle) {
        UnloadShadow(handle);
        handle = nullptr;
    }
    api = {};
}

// 候选库成功工作后，连同路径、句柄、入口表及上下文一起交换所有权。旧资源随后由临时候选对象析构处理。
void CoreDllHotReloader::Image::Swap(Image& other) noexcept {
    dll.swap(other.dll);
    pdb.swap(other.pdb);
    std::swap(handle, other.handle);
    std::swap(api, other.api);
    std::swap(context, other.context);
}

// 读取原库的最后写入时间及长度。轮询时比较它们判断是否有新版本，复制前后也检查一次，以发现复制中的改写。
bool CoreDllHotReloader::ReadStamp(SourceStamp& stamp) const {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(original_.c_str(), GetFileExInfoStandard, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }
    stamp = {info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime,
             (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow};
#else
    struct stat info{};
    if (stat(original_.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
        return false;
    }
#ifdef __APPLE__
    const auto modified = info.st_mtimespec;
#else
    const auto modified = info.st_mtim;
#endif
    stamp = {modified.tv_sec, static_cast<std::uint32_t>(modified.tv_nsec),
             static_cast<std::uintmax_t>(info.st_size)};
#endif
    return true;
}

// 把可以跨版本交接的内容写入宿主缓冲；若套接字直接归旧库持有，卸载将使会话失效，本次重载便在旧库仍有效时终止。
CoreDllError CoreDllHotReloader::CaptureState() {
    if (!network_.poll && active_.api.network_state &&
        active_.api.network_state(active_.context) != SIM_NET_OFFLINE) {
        // 只有宿主持有的连接能跨版本保留。这里提前返回，让旧库直接创建的连接继续工作。
        return CoreDllError::NetworkSessionOwnedByImage;
    }
    const auto size = active_.api.serialize_size(active_.context);
    if (size > state_.size()) {
        return CoreDllError::StateTooLarge;
    }
    if (size == 0 || !active_.api.serialize_memory(active_.context, state_.data(), size)) {
        return CoreDllError::SerializeFailed;
    }
    saved_size_ = size;
    if (active_.api.local_slot) {
        const auto assigned = active_.api.local_slot(active_.context);
        if (assigned < SIM_MAX_PLAYERS) local_slot_ = assigned;
    }
    return CoreDllError::None;
}

// 为每一版动态库生成不同文件名，运行时加载副本。开发者可以重新生成原路径上的库，下一次检查时再尝试切换。
CoreDllError CoreDllHotReloader::CopyShadow(Image& candidate) const {
    std::error_code error;
    for (;;) {
        auto filename = original_.stem();
        filename += "_live_gen" + std::to_string(NextGeneration());
        filename += original_.extension();
        auto path = original_.parent_path() / filename;
        if (fs::copy_file(original_, path, error)) {
            candidate.dll = std::move(path);
            break;
        }
        if (error != std::errc::file_exists) {
            // 复制中断时，磁盘上可能已经写入了半个文件。
            fs::remove(path, error);
            return CoreDllError::ShadowCopyFailed;
        }
    }

#ifdef _WIN32
    auto source_pdb = original_;
    source_pdb.replace_extension(".pdb");
    if (fs::exists(source_pdb, error)) {
        auto path = candidate.dll;
        path.replace_extension(".pdb");
        if (!fs::copy_file(source_pdb, path, error)) {
            if (error != std::errc::file_exists) {
                fs::remove(path, error);
            }
            return CoreDllError::ShadowCopyFailed;
        }
        candidate.pdb = std::move(path);
    }
    if (error) {
        return CoreDllError::ShadowCopyFailed;
    }
#endif
    return CoreDllError::None;
}

// 首次启动、热重载和失败回滚都走这个入口，依次恢复资源、宿主网络回调和模拟进度。
CoreDllError CoreDllHotReloader::Activate(Image& image) const {
    image.handle = LoadShadow(image.dll);
    if (!image.handle) {
        return CoreDllError::LoadFailed;
    }
    if (!BindApi(image.handle, image.api)) {
        return CoreDllError::MissingExport;
    }
    image.context = map_data_.empty()
        ? image.api.create(local_slot_, coords_)
        : image.api.create_with_map(local_slot_, coords_, map_data_.data(), map_data_.size());
    if (!image.context) {
        return CoreDllError::CreateFailed;
    }
    if (!anim_data_.empty() && (!image.api.load_animation ||
        !image.api.load_animation(image.context, anim_data_.data(), anim_data_.size()))) {
        return CoreDllError::CreateFailed;
    }
    // 存档只记录装备编号，不含目录。恢复预测步号后就不能再换目录，因此必须先装入原来的包。
    if (!weapon_data_.empty()) {
        if (!image.api.load_weapons) return CoreDllError::MissingExport;
        if (!image.api.load_weapons(image.context, weapon_data_.data(), weapon_data_.size()))
            return CoreDllError::CreateFailed;
    }
    if (network_.poll) {
        const auto error = AttachHostNetwork(image.api, image.context, network_, tactical_fetch_);
        if (error != CoreDllError::None) {
            return error;
        }
    }
    if (saved_size_ != 0 && !image.api.deserialize_memory(image.context, state_.data(), saved_size_)) {
        return CoreDllError::DeserializeFailed;
    }
    return CoreDllError::None;
}

// 重新打开旧副本，并用前面保留的状态重建实例。恢复本身也可能失败，另存 recovery_error_，不会把原先候选版失败的异常原因覆盖掉。
void CoreDllHotReloader::Recover() noexcept {
    if (!active_.dll.empty()) {
        recovery_error_ = Activate(active_);
        if (recovery_error_ != CoreDllError::None) {
            active_.Deactivate();
        }
    }
}

// 切换时再次检查源文件时间戳和大小，防止复制过程中库恰好被重新编译。新副本未能启用时尝试从旧副本重建上下文并恢复状态。
bool CoreDllHotReloader::Replace(const SourceStamp& stamp) {
    last_error_ = CoreDllError::None;
    recovery_error_ = CoreDllError::None;
    if (IsLoaded()) {
        last_error_ = CaptureState();
        if (last_error_ != CoreDllError::None) {
            return false;
        }
    }

    {
        Image candidate;
        active_.Deactivate();
        try {
            last_error_ = CopyShadow(candidate);
            if (last_error_ == CoreDllError::None) {
                SourceStamp after_copy{};
                if (!ReadStamp(after_copy) || after_copy != stamp) {
                    last_error_ = CoreDllError::SourceChangedDuringCopy;
                } else {
                    last_error_ = Activate(candidate);
                }
            }
        } catch (...) {
            candidate.Deactivate();
            Recover();
            throw;
        }

        if (last_error_ == CoreDllError::None) {
            active_.Swap(candidate);
            applied_stamp_ = stamp;
            saved_size_ = 0;
            return true;
        }
    }
    Recover();
    return false;
}

// 已有可用上下文就直接成功，首次打开则走与热替换共用的加载路径；重复 Open 不会主动更新 DLL。
bool CoreDllHotReloader::Open() {
    return IsLoaded() || ReloadNow();
}

// 先准备好宿主副本，再交给核心校验。分配失败或文件损坏时，之前能用的目录和缓存都不会丢失。
bool CoreDllHotReloader::LoadWeapons(std::span<const std::byte> weapons) {
    if (!IsLoaded() || !active_.api.load_weapons || weapons.empty()) return false;
    std::vector<std::byte> copy(weapons.begin(), weapons.end());
    if (!active_.api.load_weapons(active_.context, copy.data(), copy.size())) return false;
    weapon_data_.swap(copy);
    return true;
}

// 先在当前库里实际挂接回调，成功才把钩子和战术查询函数存入宿主。后续 Activate 将同一连接挂到新上下文上，调用者要保证 user 对象长寿。
bool CoreDllHotReloader::AttachNetwork(const SimClientNetHooks& hooks, SimClientTacticalFetch fetch) {
    if (!IsLoaded() || AttachHostNetwork(active_.api, active_.context, hooks, fetch) != CoreDllError::None) {
        return false;
    }
    network_ = hooks;
    tactical_fetch_ = fetch;
    return true;
}

// 手动重载即使时间戳未变也会尝试替换。原文件不可读时直接报错，尚未开始卸载旧版。
bool CoreDllHotReloader::ReloadNow() {
    SourceStamp stamp{};
    if (!ReadStamp(stamp)) {
        last_error_ = CoreDllError::SourceUnavailable;
        recovery_error_ = CoreDllError::None;
        return false;
    }
    return Replace(stamp);
}

// 适合逐帧查询。时间戳与上次启用的版本相同返回 NoChange，否则才走完整替换流程；调用者可以区分没有变化和尝试失败。
CoreReloadResult CoreDllHotReloader::ReloadIfChanged() {
    SourceStamp stamp{};
    if (!ReadStamp(stamp)) {
        last_error_ = CoreDllError::SourceUnavailable;
        recovery_error_ = CoreDllError::None;
        return CoreReloadResult::Failed;
    }
    if (IsLoaded() && stamp == applied_stamp_) {
        last_error_ = CoreDllError::None;
        recovery_error_ = CoreDllError::None;
        return CoreReloadResult::NoChange;
    }
    return Replace(stamp) ? CoreReloadResult::Reloaded : CoreReloadResult::Failed;
}

} // namespace bf::net
