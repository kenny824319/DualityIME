#include "engine_client.h"

#include "globals.h"
#include "pipe.h"

namespace sz {

namespace {
constexpr DWORD kCallTimeoutMs = 800;     // one key: the engine answers in a millisecond or two
constexpr DWORD kStartWaitMs = 2500;      // the engine loads its dictionary in about half a second
constexpr DWORD kStartRetryMs = 10000;    // don't keep starting it over and over
}

// #92 (the user 2026-11-28 chose this): the engine makes its pipe first and loads the dictionary and the model after,
// so the first key after it starts waits on that - 0.4-0.6 s here, 0.8-2 s with a quarter of one processor
// (docs/superpowers/items/92), past kCallTimeoutMs, and that key went to the app as a letter. The engine may be loading
// when this client starts it, finds its pipe busy (one instance until it serves) or has just connected to it: the first
// reply then waits until kStartWaitMs after the key's call began (long_from_), kCallTimeoutMs at least, and a busy pipe
// is waited for until the same deadline - one deadline for every wait of one key, a reconnect's too (a connection that
// breaks is tried again once while it lasts, with what is left of it), so its worst case is no longer than before (the
// pipe late, then 0.8 s, then once more; code-reviewer findings #292, #293, #296, #312). A long wait that runs out
// (long_spent_) means the engine is stuck: none again for kStartRetryMs, 0.8 s a key as before (findings #291).
bool EngineClient::may_wait_long(DWORD now) const {
    return !(long_spent_set_ && now - long_spent_ < kStartRetryMs);
}

DWORD EngineClient::long_left(DWORD now) const {
    DWORD spent = long_from_set_ ? now - long_from_ : 0;
    return spent >= kStartWaitMs ? 0 : kStartWaitMs - spent;
}

void EngineClient::spent_long() {
    long_spent_ = GetTickCount();
    long_spent_set_ = true;
}

DWORD EngineClient::reply_wait() const {
    DWORD now = GetTickCount();
    if (!fresh_ || !may_wait_long(now)) return kCallTimeoutMs;
    DWORD left = long_left(now);
    return left > kCallTimeoutMs ? left : kCallTimeoutMs;
}

EngineClient::~EngineClient() {
    close();
    if (event_) CloseHandle(event_);
}

void EngineClient::close() {
    if (pipe_ != INVALID_HANDLE_VALUE) CloseHandle(pipe_);
    pipe_ = INVALID_HANDLE_VALUE;
    fresh_ = false;
}

void EngineClient::start_engine() {
    // started at sign-in normally; this covers the first run and crashes.
    // (Microsoft Store apps may not start programs: they just wait for it.)
    std::wstring exe = module_dir(g_module) + L"DualityIMEEngine.exe";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\"";
    if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS | CREATE_NO_WINDOW,
                       nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

bool EngineClient::connect(DWORD began) {
    std::wstring name = pipe_name_.empty() ? engine_pipe_name() : pipe_name_;
    bool started = false;
    long_from_ = began;  // (#92: the waits below and the first reply's end kStartWaitMs after the key began, #312)
    long_from_set_ = true;
    for (;;) {
        pipe_ = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe_ != INVALID_HANDLE_VALUE) break;
        DWORD err = GetLastError();
        if (err == ERROR_PIPE_BUSY) {
            // (#92: one instance while the engine loads - the next comes once it serves: waited for as for the reply)
            DWORD now = GetTickCount();
            DWORD wait = 200;
            if (may_wait_long(now)) {
                DWORD left = long_left(now);
                if (left > wait) wait = left;
            }
            if (!WaitNamedPipeW(name.c_str(), wait)) {
                // (ran out - not the engine gone meanwhile, ERROR_FILE_NOT_FOUND: findings #295)
                if (wait > 200 && GetLastError() == ERROR_SEM_TIMEOUT) spent_long();
                return false;
            }
            continue;
        }
        if (err != ERROR_FILE_NOT_FOUND || !pipe_name_.empty()) return false;  // (a test's pipe: no engine started)
        DWORD now = GetTickCount();
        if (!started) {
            if (last_start_ && now - last_start_ < kStartRetryMs) return false;
            last_start_ = now;
            start_engine();
            started = true;
        }
        if (long_left(now) == 0) return false;  // (its pipe not up by the key's deadline)
        Sleep(50);
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(pipe_, &mode, nullptr, nullptr);
    fresh_ = true;
    return true;
}

bool EngineClient::call(const Json& request, Json& reply) {
    // (#92: every wait of this key - the pipe, the first reply, a reconnect's - ends kStartWaitMs after this, findings #312)
    DWORD began = GetTickCount();
    if (pipe_ == INVALID_HANDLE_VALUE && !connect(began)) return false;
    if (!event_) event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::string out = request.dump();
    std::string in(65536, '\0');
    for (int attempt = 0; attempt < 2; ++attempt) {
        OVERLAPPED ov{};
        ov.hEvent = event_;
        ResetEvent(event_);
        DWORD n = 0;
        BOOL ok = TransactNamedPipe(pipe_, out.data(), static_cast<DWORD>(out.size()), in.data(),
                                    static_cast<DWORD>(in.size()), &n, &ov);
        DWORD err = ok ? 0 : GetLastError();
        if (!ok && err == ERROR_IO_PENDING) {
            DWORD wait = reply_wait();
            if (WaitForSingleObject(event_, wait) != WAIT_OBJECT_0) {
                if (wait > kCallTimeoutMs) spent_long();  // (a long wait ran out: stuck, #92)
                CancelIo(pipe_);
                GetOverlappedResult(pipe_, &ov, &n, TRUE);
                close();  // stuck: start over with the next key
                return false;
            }
            ok = GetOverlappedResult(pipe_, &ov, &n, FALSE);
            err = ok ? 0 : GetLastError();
        }
        if (ok || err == ERROR_MORE_DATA) {
            std::string msg(in.data(), n);
            while (!ok && err == ERROR_MORE_DATA) {  // a long reply: read the rest
                DWORD more = 0;
                OVERLAPPED ov2{};
                ov2.hEvent = event_;
                ResetEvent(event_);
                ok = ReadFile(pipe_, in.data(), static_cast<DWORD>(in.size()), &more, &ov2);
                err = ok ? 0 : GetLastError();
                if (!ok && err == ERROR_IO_PENDING) {
                    if (WaitForSingleObject(event_, kCallTimeoutMs) != WAIT_OBJECT_0) {
                        // (the cancelled read ended before ov2 and in go: the kernel would write them after, findings
                        // #433 - as the first part's timeout does)
                        CancelIo(pipe_);
                        GetOverlappedResult(pipe_, &ov2, &more, TRUE);
                        close();
                        return false;
                    }
                    ok = GetOverlappedResult(pipe_, &ov2, &more, FALSE);
                    err = ok ? 0 : GetLastError();
                }
                msg.append(in.data(), more);
            }
            bool parsed = false;
            reply = Json::parse(msg, &parsed);
            fresh_ = false;  // (it answered: loaded)
            return parsed;
        }
        // the engine went away (an engine replaced, or restarting itself unelevated): reconnect once, while the key's
        // deadline lasts, the reconnected waits within what is left of it (a reply 0.8 s at least, as before #92) - not a
        // second long wait (code-reviewer findings #296, #312; /code-review high #306: at once, as before)
        close();
        // (this key's began, not long_from_: a connection made by a key before has an older one)
        if (attempt == 0 && (GetTickCount() - began >= kStartWaitMs || !connect(began))) return false;
    }
    return false;
}

}  // namespace sz
