// Talks to DualityIMEEngine.exe through its named pipe. Every call has a
// short time limit: if the engine is missing or stuck, keys go straight to the
// app instead of freezing it.
#pragma once
#include <windows.h>

#include <string>
#include <utility>

#include "json.h"

namespace sz {

class EngineClient {
public:
    EngineClient() = default;
    // (a pipe of the test's own - cpp/tools/engine_client_test.cpp, #92: the engine's name is taken by the engine the user
    // types with; no engine is started for it)
    explicit EngineClient(std::wstring pipe_name) : pipe_name_(std::move(pipe_name)) {}
    ~EngineClient();
    // false if the engine could not be reached in time
    bool call(const Json& request, Json& reply);
    bool connected() const { return pipe_ != INVALID_HANDLE_VALUE; }

private:
    bool connect(DWORD began);  // (began: when the call that connects began - its waits end kStartWaitMs after it)
    void close();
    void start_engine();
    // #92: how long the first reply (and a busy pipe) may take while the engine may still be loading (engine_client.cpp)
    DWORD reply_wait() const;
    bool may_wait_long(DWORD now) const;
    DWORD long_left(DWORD now) const;
    void spent_long();
    std::wstring pipe_name_;  // (empty: the engine's, engine_pipe_name())
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    HANDLE event_ = nullptr;
    DWORD last_start_ = 0;  // GetTickCount when we last tried to start the engine
    bool fresh_ = false;    // connected and no reply yet: the engine may still be loading (#92)
    // (#92; each tick with a flag of its own: "| 1" to keep a tick off 0 made it one ahead of GetTickCount within the
    // same 15.6 ms tick, now - tick wrapped round, and the stuck engine's 10 s were missed - sz_pipetest, 3 runs of 5)
    bool long_from_set_ = false;  // the call that made this connection began at long_from_ (its waits share one deadline)
    DWORD long_from_ = 0;
    bool long_spent_set_ = false;  // a long wait ran out at long_spent_: the engine stuck
    DWORD long_spent_ = 0;
};

}  // namespace sz
