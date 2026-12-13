#include "room_control.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#else
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <memory>
#include <netdb.h>
#include <optional>
#include <poll.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace room {
#ifdef _WIN32
// WinHTTP 会返回需要显式关闭的系统句柄。用这个对象包住它，函数正常结束或因异常返回都会清理资源。
struct HttpHandle {
    HINTERNET h{};
    // 句柄对象离开作用域就关闭 WinHTTP 资源，提前返回或抛异常也会走同一释放路径。
    ~HttpHandle() { if (h) WinHttpCloseHandle(h); }
    // 允许把包装对象直接传给要求 HINTERNET 的系统函数，临时借用句柄不转移释放责任。
    operator HINTERNET() const { return h; }
};
// WinHTTP 的地址接口使用宽字符。先询问转码后的长度，再分配恰好的空间把传入的 UTF-8 地址或方法名转换过去。
inline std::wstring Wide(std::string_view s) {
    const auto n = MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),int(s.size()),nullptr,0);
    std::wstring w(n,L'\0');
    if (n) MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),int(s.size()),w.data(),n);
    return w;
}
std::string Http(std::string_view url, std::string_view verb,
                        const std::string& body, std::string_view token) {
    auto wide = Wide(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize=sizeof(parts);
    parts.dwHostNameLength=parts.dwUrlPathLength=parts.dwExtraInfoLength=DWORD(-1);
    if (!WinHttpCrackUrl(wide.c_str(),DWORD(wide.size()),0,&parts) || parts.nScheme!=INTERNET_SCHEME_HTTP)
        throw std::runtime_error("Expected HTTP control-plane URL");
    std::wstring host(parts.lpszHostName,parts.dwHostNameLength);
    std::wstring path(parts.lpszUrlPath,parts.dwUrlPathLength);
    if (parts.dwExtraInfoLength) path.append(parts.lpszExtraInfo,parts.dwExtraInfoLength);
    HttpHandle session{WinHttpOpen(L"BF Room/1",WINHTTP_ACCESS_TYPE_NO_PROXY,nullptr,nullptr,0)};
    if (!session.h) throw std::runtime_error("HTTP init failed");
    WinHttpSetTimeouts(session,4000,4000,5000,15000);
    HttpHandle connection{WinHttpConnect(session,host.c_str(),parts.nPort,0)};
    if (!connection.h) throw std::runtime_error("HTTP connect failed");
    HttpHandle request{WinHttpOpenRequest(connection,Wide(verb).c_str(),path.c_str(),nullptr,nullptr,nullptr,0)};
    // 带房间凭据的请求只发往原定地址。此处关闭自动重定向，随后还会核查 HTTP 状态码；发出请求本身并不表示平台已经接受战报。
    DWORD redirect=WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!request.h || !WinHttpSetOption(request,WINHTTP_OPTION_REDIRECT_POLICY,&redirect,sizeof(redirect)))
        throw std::runtime_error("HTTP request init failed");
    std::wstring headers = L"Content-Type: application/json\r\n";
    if (!token.empty()) headers += L"Authorization: Bearer " + Wide(token) + L"\r\n";
    // 这是同步请求，会在收到应答或超时之前占用调用线程。登录、获取房票和结算可以在实时对局循环之外使用它。
    if (!WinHttpSendRequest(request,headers.c_str(),DWORD(headers.size()),
        body.empty()?nullptr:const_cast<char*>(body.data()),DWORD(body.size()),DWORD(body.size()),0) ||
        !WinHttpReceiveResponse(request,nullptr))
        throw std::runtime_error("HTTP request failed");
    DWORD status=0, length=sizeof(status);
    if (!WinHttpQueryHeaders(request,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX,&status,&length,WINHTTP_NO_HEADER_INDEX) || status != 200)
        throw std::runtime_error("HTTP response status " + std::to_string(status));
    std::string result;
    // 分块读取响应直到本次返回 0 字节为止。累计大小还有上限，避免异常回复让窗口或服务器无限扩充字符串。
    char chunk[4096]; DWORD count=0;
    do {
        if (!WinHttpReadData(request,chunk,sizeof(chunk),&count) || result.size()+count>1024*1024)
            throw std::runtime_error("HTTP response read failed");
        result.append(chunk,count);
    } while (count);
    return result;
}
#else
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr std::size_t kMaxBody = 1024 * 1024;

// 每次只为一个请求开连接。无论正常返回还是中途报错，都要归还系统的套接字。
struct Socket {
    int fd;
    ~Socket() { if (fd >= 0) ::close(fd); }
};

// 套接字设为非阻塞，等到可读或可写才操作。分批收发共用同一截止时刻，避免慢速回复无限续期。
bool WaitFor(int fd, short events, Clock::time_point deadline) {
    pollfd p{fd, events, 0};
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (left <= 0ms) return false;
        const int ready = ::poll(&p, 1, static_cast<int>(left.count()));
        if (ready < 0 && errno == EINTR) continue;
        // 连接关闭时也可能还有数据可读。交给 recv 判断是否真的读完。
        return ready > 0 && !(p.revents & POLLNVAL);
    }
}

bool Connect(int fd, const addrinfo& address, Clock::time_point deadline) {
    if (fd < 0 || ::fcntl(fd, F_SETFL, O_NONBLOCK) < 0) return false;
#ifdef SO_NOSIGPIPE
    // 部分系统通过套接字选项抑制断线信号，Linux 则在 send 时单独指定。
    const int enabled = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0) return false;
#endif
    if (::connect(fd, address.ai_addr, address.ai_addrlen) == 0) return true;
    if (errno != EINPROGRESS || !WaitFor(fd, POLLOUT, deadline)) return false;
    // 非阻塞连接失败也会唤醒 poll，必须再取一次实际连接结果。
    int error = 0;
    socklen_t length = sizeof(error);
    return ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && !error;
}

void SendAll(int fd, std::string_view request) {
    const auto deadline = Clock::now() + 5s;
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    while (!request.empty()) {
        if (!WaitFor(fd, POLLOUT, deadline)) throw std::runtime_error("HTTP 发送超时");
        const auto n = ::send(fd, request.data(), request.size(), flags);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) throw std::runtime_error("HTTP 发送失败");
        request.remove_prefix(static_cast<std::size_t>(n));
    }
}

// TCP 的一次接收可能只有半行，也可能包含多行和一部分正文。读完一段就移走视图的开头，保留后面的字节。
class Response {
    int fd_;
    const Clock::time_point deadline_ = Clock::now() + 15s;
    char buffer_[4096];
    std::string_view pending_;
    std::string line_;

    bool Available() {
        while (pending_.empty()) {
            if (!WaitFor(fd_, POLLIN, deadline_)) throw std::runtime_error("HTTP 接收超时");
            const auto n = ::recv(fd_, buffer_, sizeof(buffer_), 0);
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (n < 0) throw std::runtime_error("HTTP 接收失败");
            if (n == 0) return false;
            pending_ = {buffer_, static_cast<std::size_t>(n)};
        }
        return true;
    }

    // 按 HTTP 约定读取一行，返回值不含行末的回车换行，只借用到下次读行为止。
    std::string_view Line() {
        line_.clear();
        while (line_.size() < 8192 && Available()) {
            line_ += pending_.front();
            pending_.remove_prefix(1);
            if (line_.ends_with("\r\n")) return std::string_view(line_).substr(0, line_.size() - 2);
        }
        throw std::runtime_error("HTTP 行过长或未读完整");
    }

    void Append(std::string& out, std::size_t count) {
        if (count > kMaxBody - out.size()) throw std::runtime_error("HTTP 正文超过 1 MiB");
        while (count) {
            if (!Available()) throw std::runtime_error("HTTP 正文被截断");
            const auto n = std::min(count, pending_.size());
            out.append(pending_.data(), n);
            pending_.remove_prefix(n);
            count -= n;
        }
    }

    static bool Equal(std::string_view a, std::string_view b) {
        return a.size() == b.size() && ::strncasecmp(a.data(), b.data(), a.size()) == 0;
    }

public:
    explicit Response(int fd) : fd_(fd) {}
    std::string Read() {
        // 与 Windows 保持一致，只接受 200，不跟随重定向发送房间凭据。
        const auto status = Line();
        if (!(status.starts_with("HTTP/1.1 ") || status.starts_with("HTTP/1.0 ")) ||
            status.size() < 12 || (status.size() > 12 && status[12] != ' '))
            throw std::runtime_error("HTTP 状态行错误");
        if (status.substr(9, 3) != "200")
            throw std::runtime_error("HTTP response status " + std::string(status.substr(9, 3)));
        std::optional<std::size_t> length;
        bool chunked = false;
        std::size_t header_size = 0;
        for (;;) {
            const auto line = Line();
            if (line.empty()) break;
            header_size += line.size() + 2;
            const auto colon = line.find(':');
            if (header_size > 65536 || !colon || colon == line.npos)
                throw std::runtime_error("HTTP 响应头错误");
            const auto key = line.substr(0, colon);
            auto value = line.substr(colon + 1);
            while (value.starts_with(' ') || value.starts_with('\t')) value.remove_prefix(1);
            while (value.ends_with(' ') || value.ends_with('\t')) value.remove_suffix(1);
            if (Equal(key, "Content-Length")) {
                if (length || chunked) throw std::runtime_error("HTTP 正文长度冲突");
                length = Number<std::size_t>(value);
            } else if (Equal(key, "Transfer-Encoding")) {
                if (length || chunked || !Equal(value, "chunked"))
                    throw std::runtime_error("HTTP 传输编码错误");
                chunked = true;
            }
        }
        // 三种结束方式分别是固定长度、长度为零的最后一块、服务器关闭连接。
        std::string result;
        if (length) {
            Append(result, *length);
        } else if (chunked) {
            for (;;) {
                const auto line = Line();
                const auto size = Number<std::size_t>(line.substr(0, line.find(';')), 16);
                if (!size) break;
                Append(result, size);
                if (!Line().empty()) throw std::runtime_error("HTTP 分块缺少换行");
            }
            // 最后一块之后可能还有附加字段，空行才表示完整结束。
            while (!Line().empty()) {
                header_size += line_.size();
                if (header_size > 65536) throw std::runtime_error("HTTP 附加字段过长");
            }
        } else {
            while (Available()) Append(result, pending_.size());
        }
        return result;
    }
};
} // namespace

std::string Http(std::string_view url, std::string_view verb,
                 const std::string& body, std::string_view token) {
    // 请求行和凭据都要拒绝换行等控制字符，防止一个值被解释成额外的请求头。
    const auto clean = [](std::string_view text) {
        return std::none_of(text.begin(), text.end(), [](unsigned char c) { return c <= 32 || c == 127; });
    };
    if (!url.starts_with("http://") || !clean(url) || !clean(token) || !clean(verb) || verb.empty())
        throw std::runtime_error("HTTP 请求参数错误");
    url.remove_prefix(7);
    url = url.substr(0, url.find('#'));
    const auto authority = url.substr(0, url.find_first_of("/?"));
    const auto target = url.substr(authority.size());
    // 域名和 IPv4 可直接写端口，IPv6 用方括号包住地址，例如 [::1]:8080。
    auto host = authority;
    auto suffix = std::string_view{};
    if (host.starts_with('[')) {
        const auto end = host.find(']');
        if (end == host.npos) throw std::runtime_error("HTTP IPv6 地址错误");
        suffix = host.substr(end + 1);
        host = host.substr(1, end - 1);
    } else if (const auto colon = host.find(':'); colon != host.npos) {
        suffix = host.substr(colon);
        host = host.substr(0, colon);
    }
    if (host.empty() || host.find('@') != host.npos || (!suffix.empty() && !suffix.starts_with(':')))
        throw std::runtime_error("HTTP 主机地址错误");
    const auto port = suffix.empty() ? 80 : Number<std::uint16_t>(suffix.substr(1));
    if (!port) throw std::runtime_error("HTTP 端口错误");
    std::string request(verb);
    request += target.starts_with('/') ? " " : " /";
    request.append(target).append(" HTTP/1.1\r\nHost: ").append(authority);
    request += "\r\nConnection: close\r\nContent-Type: application/json\r\n";
    if (!token.empty()) request.append("Authorization: Bearer ").append(token).append("\r\n");
    request += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    request += body;

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo* first = nullptr;
    if (::getaddrinfo(std::string(host).c_str(), std::to_string(port).c_str(), &hints, &first) != 0)
        throw std::runtime_error("HTTP 主机解析失败");
    std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> addresses(first, ::freeaddrinfo);
    const auto deadline = Clock::now() + 4s;
    // 同一域名可能有多个地址。只在连接失败时换地址，已经发送过的战报不能自动重复提交。
    for (auto* a = addresses.get(); a && Clock::now() < deadline; a = a->ai_next) {
        Socket socket{::socket(a->ai_family, a->ai_socktype, a->ai_protocol)};
        if (!Connect(socket.fd, *a, deadline)) continue;
        SendAll(socket.fd, request);
        return Response(socket.fd).Read();
    }
    throw std::runtime_error("HTTP 连接失败");
}
#endif
}
