// SPDX-License-Identifier: MIT
// The native engine's IPC server on Glasir's pipe (\\.\pipe\glasir): enough
// of mpv's JSON IPC that the tools drive and inspect it as they do mpv. One
// request a line, {"command": [...], "request_id": N}; one answer a line,
// {"request_id": N, "error": "success", "data": ...}.
//
// get_property is answered on the pipe's thread from what the handler
// returns (it must be safe to call from there); everything else is handed to
// the handler's command(), which queues it for the engine's thread, and is
// answered at once.
#pragma once
#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace glasir::native {

struct IpcHandler {
    // A property's value as JSON text, or nullopt if there is none by that name.
    std::function<std::optional<std::string>(const std::string &name)> get_property;
    // Any other command (quit, keypress, set_property, script-message...):
    // false if it is not known.
    std::function<bool(const std::vector<std::string> &words)> command;
};

class IpcServer {
public:
    IpcServer() = default;
    IpcServer(const IpcServer &) = delete;
    IpcServer &operator=(const IpcServer &) = delete;
    ~IpcServer() { stop(); }

    bool start(const std::wstring &pipe, IpcHandler handler);
    void stop();

private:
    void accept_loop();
    void serve(HANDLE pipe);
    std::string answer(const std::string &line);

    std::wstring name_;
    IpcHandler handler_;
    HANDLE stop_ = nullptr;
    std::thread thread_;
    std::mutex m_;
    struct Client {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;  // set by the thread as it ends
    };
    std::vector<Client> clients_;  // finished ones are joined as the next connects
};

// A JSON string, quoted and escaped (UTF-8 in, UTF-8 out).
std::string json_string(const std::string &s);

}  // namespace glasir::native
