// SPDX-License-Identifier: MIT
#include "ipc_server.h"

#include <cmath>
#include <cstdio>

#include "json.h"
#include "log.h"

namespace glasir::native {

std::string json_string(const std::string &s) {
    std::string out = "\"";
    for (const unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char hex[8];
                std::snprintf(hex, sizeof(hex), "\\u%04x", c);
                out += hex;
            } else {
                out += char(c);
            }
        }
    }
    return out + "\"";
}

namespace {

// A command word: mpv's commands take strings, numbers and flags alike.
std::string word(const Json &j) {
    switch (j.type()) {
    case Json::Type::String: return j.string();
    case Json::Type::Bool: return j.boolean() ? "yes" : "no";
    case Json::Type::Number: {
        const double v = j.number();
        char text[32];
        if (v == std::floor(v) && std::abs(v) < 1e15) std::snprintf(text, sizeof(text), "%.0f", v);
        else std::snprintf(text, sizeof(text), "%g", v);
        return text;
    }
    default: return "";
    }
}

// Waits for an overlapped operation or the stop event. False on stop or failure.
bool finish(HANDLE pipe, OVERLAPPED &ov, HANDLE stop, DWORD &bytes) {
    HANDLE handles[] = {ov.hEvent, stop};
    const DWORD w = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    if (w != WAIT_OBJECT_0) {
        CancelIoEx(pipe, &ov);
        GetOverlappedResult(pipe, &ov, &bytes, TRUE);
        return false;
    }
    return GetOverlappedResult(pipe, &ov, &bytes, FALSE) != 0;
}

}  // namespace

bool IpcServer::start(const std::wstring &pipe, IpcHandler handler) {
    name_ = pipe;
    handler_ = std::move(handler);
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_) return false;
    thread_ = std::thread([this] { accept_loop(); });
    return true;
}

void IpcServer::stop() {
    if (!stop_) return;
    SetEvent(stop_);
    if (thread_.joinable()) thread_.join();
    std::vector<Client> clients;
    {
        std::lock_guard<std::mutex> lock(m_);
        clients.swap(clients_);
    }
    for (auto &c : clients)
        if (c.thread.joinable()) c.thread.join();
    CloseHandle(stop_);
    stop_ = nullptr;
}

void IpcServer::accept_loop() {
    bool logged = false;
    for (;;) {
        if (WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) return;
        HANDLE pipe = CreateNamedPipeW(name_.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                       PIPE_UNLIMITED_INSTANCES, 64 * 1024, 64 * 1024, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            if (!logged) log(L"native: IPC pipe {} could not be made (error {})", name_, GetLastError());
            logged = true;
            if (WaitForSingleObject(stop_, 500) == WAIT_OBJECT_0) return;
            continue;
        }
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool connected = ConnectNamedPipe(pipe, &ov) != 0;
        if (!connected) {
            const DWORD e = GetLastError();
            DWORD bytes = 0;
            if (e == ERROR_PIPE_CONNECTED) connected = true;
            else if (e == ERROR_IO_PENDING) connected = finish(pipe, ov, stop_, bytes);
        }
        CloseHandle(ov.hEvent);
        if (!connected) {
            CloseHandle(pipe);
            if (WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) return;
            continue;
        }
        std::lock_guard<std::mutex> lock(m_);
        // The tools connect for each question: threads that are done are
        // joined here, so they do not pile up over a long session.
        std::erase_if(clients_, [](Client &c) {
            if (!c.done->load()) return false;
            c.thread.join();
            return true;
        });
        auto done = std::make_shared<std::atomic<bool>>(false);
        clients_.push_back({std::thread([this, pipe, done] {
                                serve(pipe);
                                done->store(true);
                            }),
                            done});
    }
}

void IpcServer::serve(HANDLE pipe) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::string buffer;
    char chunk[4096];
    for (;;) {
        ResetEvent(ov.hEvent);
        DWORD got = 0;
        if (!ReadFile(pipe, chunk, sizeof(chunk), &got, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING || !finish(pipe, ov, stop_, got)) break;
        } else if (!GetOverlappedResult(pipe, &ov, &got, FALSE)) {
            break;
        }
        if (got == 0) break;
        buffer.append(chunk, got);
        size_t nl;
        while ((nl = buffer.find('\n')) != std::string::npos) {
            std::string line = buffer.substr(0, nl);
            buffer.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            const std::string reply = answer(line) + "\n";
            ResetEvent(ov.hEvent);
            DWORD written = 0;
            if (!WriteFile(pipe, reply.data(), DWORD(reply.size()), &written, &ov)) {
                if (GetLastError() != ERROR_IO_PENDING || !finish(pipe, ov, stop_, written)) goto done;
            }
        }
    }
done:
    CloseHandle(ov.hEvent);
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
}

std::string IpcServer::answer(const std::string &line) {
    const auto json = Json::parse(line);
    std::string id = "0";
    std::vector<std::string> words;
    if (json && json->is(Json::Type::Object)) {
        if (const Json *r = json->get("request_id")) id = word(*r);
        if (const Json *c = json->get("command"))
            for (const Json &w : c->items()) words.push_back(word(w));
    } else if (!line.empty() && line.front() != '{') {
        // mpv also takes a plain line of words ("quit", "keypress f").
        size_t at = 0;
        while (at < line.size()) {
            const size_t space = line.find(' ', at);
            const size_t end = space == std::string::npos ? line.size() : space;
            if (end > at) words.push_back(line.substr(at, end - at));
            at = end + 1;
        }
    }
    auto reply = [&](const char *error, const std::string &data = "") {
        std::string out = "{\"request_id\":" + id + ",\"error\":\"" + error + "\"";
        if (!data.empty()) out += ",\"data\":" + data;
        return out + "}";
    };
    if (words.empty()) return reply("invalid parameter");
    if (words[0] == "get_property" || words[0] == "get_property_string") {
        if (words.size() < 2) return reply("invalid parameter");
        const auto value = handler_.get_property ? handler_.get_property(words[1]) : std::nullopt;
        if (!value) return reply("property unavailable");
        return reply("success", *value);
    }
    if (words[0] == "client_name") return reply("success", json_string("glasir-native"));
    if (words[0] == "observe_property" || words[0] == "unobserve_property" || words[0] == "disable_event" ||
        words[0] == "enable_event" || words[0] == "request_log_messages")
        return reply("success");  // nothing is pushed: the tools ask
    if (!handler_.command || !handler_.command(words)) return reply("invalid parameter");
    return reply("success");
}

}  // namespace glasir::native
