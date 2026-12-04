// Tests of the input method's pipe client while the engine may still be loading (#92, cpp/tip/engine_client.cpp): a fake
// engine on a pipe of the test's own answers late, never, or holds its only pipe instance, and the client's calls are
// timed. The end-to-end tests cannot make the first request on a connection a key (the state sent when the box gets the
// focus takes the long wait first: code-reviewer findings #297), so these hold the rule itself. Every wait of the fake
// engine has a time limit: a test that goes wrong fails, it does not hang.
// The upper limits hold the waits the user chose (2.5 s at most, 0.8 s after): a client waiting 4 s or 1.4 s fails
// (findings #304). They stand on a busy computer because the test runs above the normal programs (main, #301).
//   sz_pipetest     run the tests, print "ok ..." lines and "all passed", exit 1 on a failure
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "engine_client.h"

namespace sz {
HINSTANCE g_module = nullptr;  // (engine_client.cpp's start_engine reads it; never started for a test's pipe)
}

static int failures = 0;

static void check(const char* what, bool ok, double seconds) {
    std::printf("%s  %s (%.2f s)\n", ok ? "ok  " : "FAIL", what, seconds);
    std::fflush(stdout);
    if (!ok) ++failures;
}

static std::wstring pipe_name(const wchar_t* tag) {
    return L"\\\\.\\pipe\\DualityIME-pipetest-" + std::to_wstring(GetCurrentProcessId()) + L"-" + tag;
}

static HANDLE make_instance(const std::wstring& name) {
    return CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, nullptr);
}

// overlapped I/O on the fake engine's side, given up after ms
static bool finish(HANDLE pipe, OVERLAPPED& ov, BOOL ok, DWORD ms) {
    DWORD err = ok ? 0 : GetLastError();
    bool done = ok || err == ERROR_PIPE_CONNECTED;
    if (!done && err == ERROR_IO_PENDING) {
        DWORD n = 0;
        if (WaitForSingleObject(ov.hEvent, ms) == WAIT_OBJECT_0) {
            done = GetOverlappedResult(pipe, &ov, &n, FALSE) != FALSE;
        } else {
            CancelIo(pipe);
            GetOverlappedResult(pipe, &ov, &n, TRUE);
        }
    }
    CloseHandle(ov.hEvent);
    return done;
}

static bool wait_client(HANDLE pipe, DWORD ms) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return finish(pipe, ov, ConnectNamedPipe(pipe, &ov), ms);
}

static bool read_request(HANDLE pipe, DWORD ms) {
    char buf[4096];
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return finish(pipe, ov, ReadFile(pipe, buf, sizeof buf, nullptr, &ov), ms);
}

static void answer(HANDLE pipe) {
    static const char reply[] = "{\"ok\":true}";
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    finish(pipe, ov, WriteFile(pipe, reply, sizeof reply - 1, nullptr, &ov), 3000);
}

static void drop(HANDLE pipe) {
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
}

// One connection of the fake engine: `requests` requests read, the first answered after first_ms (-1: never - held
// hold_ms, then dropped), the others at once.
static void serve(HANDLE pipe, int first_ms, int requests, int hold_ms = 0) {
    if (wait_client(pipe, 6000)) {
        for (int i = 0; i < requests && read_request(pipe, 6000); ++i) {
            if (i == 0 && first_ms < 0) {
                Sleep(hold_ms);
                break;
            }
            if (i == 0) Sleep(first_ms);
            answer(pipe);
        }
    }
    drop(pipe);
}

// An engine that dies under the client: the first instance (connected) reads a request, holds it hold_ms and drops it;
// the next instance, made once the first is connected, answers its request next_ms late.
static void dies_then_next(const std::wstring& name, HANDLE first, int hold_ms, int next_ms) {
    std::thread next;
    if (wait_client(first, 6000)) {
        HANDLE second = make_instance(name);
        next = std::thread([second, next_ms] { serve(second, next_ms, 1); });
        if (read_request(first, 6000)) Sleep(hold_ms);
    }
    drop(first);
    if (next.joinable()) next.join();
}

static bool call(sz::EngineClient& c, double& seconds) {
    sz::Json req = sz::Json::object();
    req["op"] = sz::Json("state");
    sz::Json reply;
    auto t = std::chrono::steady_clock::now();
    bool ok = c.call(req, reply);
    seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
    return ok;
}

int main() {
    // Each case sets when the fake engine answers and in what order the calls come; a busy computer must not move
    // them: one CPU shared with 3 busy loops started a new thread 0.5-1.3 s late and woke a client thread 0.9 s late
    // (findings #301, measured with a timeline). Above the normal programs both sides keep to it; this checks the
    // client's waits, not how a slow computer behaves (the e2e -SlowStart cases and the load times do that). It only
    // waits and sleeps, never spins.
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    double s = 0;
    {  // a fresh connection to an engine still loading: its first reply 1.5 s late is waited for (it was 0.8 s)
        std::wstring name = pipe_name(L"late");
        HANDLE inst = make_instance(name);
        std::thread engine([inst] { serve(inst, 1500, 2); });
        sz::EngineClient c(name);
        bool ok = call(c, s);
        check("first reply 1.5 s late on a fresh connection: answered", ok && s >= 1.3 && s < 2.4, s);
        ok = call(c, s);
        check("the next call: at once", ok && s < 0.5, s);
        engine.join();
    }
    {  // a reply late once the engine answered: not waited for beyond 0.8 s (the key goes on to the app, as before)
        std::wstring name = pipe_name(L"later");
        HANDLE inst = make_instance(name);
        std::thread engine([inst] {
            if (wait_client(inst, 6000) && read_request(inst, 6000)) {
                answer(inst);
                if (read_request(inst, 6000)) {  // the second request: answered 1.5 s late, so a client still waiting
                    Sleep(1500);                 // long gets it (ok) - answered / given up tells it, not the time
                    answer(inst);                // limit (findings #303)
                }
            }
            drop(inst);
        });
        sz::EngineClient c(name);
        bool ok = call(c, s);
        check("first reply at once", ok && s < 0.5, s);
        ok = call(c, s);
        check("a later reply 1.5 s late: given up at 0.8 s", !ok && s >= 0.7 && s < 1.2, s);
        engine.join();
    }
    {  // an engine that never answers: one long wait, then 0.8 s a call for 10 s (not 2.5 s a key). As the engine, the
       // next instance is made once one is connected
        std::wstring name = pipe_name(L"stuck");
        HANDLE first = make_instance(name);
        std::thread engine([name, first] {
            std::thread next;
            if (wait_client(first, 6000)) {
                HANDLE second = make_instance(name);
                next = std::thread([second] { serve(second, 1500, 1); });  // (answers 1.5 s late)
                if (read_request(first, 6000)) Sleep(5000);                // (held 5 s, never answered)
            }
            drop(first);
            if (next.joinable()) next.join();
        });
        sz::EngineClient c(name);
        bool ok = call(c, s);
        check("never answered: given up at 2.5 s", !ok && s >= 2.3 && s < 3.0, s);
        ok = call(c, s);
        std::printf("      (the call %s)\n", ok ? "answered" : "given up");
        check("then a reply 1.5 s late on the next connection: 0.8 s only", !ok && s >= 0.7 && s < 1.2, s);
        engine.join();
    }
    {  // the pipe busy while the engine loads (its one instance taken by another program's first request): waited for
        std::wstring name = pipe_name(L"busy");
        HANDLE first = make_instance(name);
        std::thread engine([name, first] {
            std::thread other([first] { serve(first, 1200, 1); });  // (the other program's request, answered once loaded)
            Sleep(1000);                                             // (loading: no second instance yet)
            serve(make_instance(name), 0, 1);                        // (loaded: the next instance, answered at once)
            other.join();
        });
        sz::EngineClient other(name), c(name);
        std::thread taker([&other] {
            double t = 0;
            call(other, t);
        });
        Sleep(150);
        bool ok = call(c, s);
        check("the pipe busy 1 s while loading: waited for and answered", ok && s >= 0.6 && s < 2.4, s);
        taker.join();
        engine.join();
    }
    // A connection that breaks (an engine replaced, restarting itself unelevated, or dying while it loads) is tried again
    // once while the key's one deadline lasts (2.5 s from the call), the reconnected waits within what is left of it:
    // findings #306, #312, #313
    {  // broken at once: reconnected and answered by the next instance, as before #92
        std::wstring name = pipe_name(L"broken");
        HANDLE first = make_instance(name);
        std::thread engine([name, first] { dies_then_next(name, first, 0, 0); });
        sz::EngineClient c(name);
        bool ok = call(c, s);
        check("a fresh connection broken at once: reconnected and answered", ok && s < 0.5, s);
        engine.join();
    }
    {  // an established connection whose engine goes away while typing (replaced, updated): the key reconnects at once,
       // as before #92 - the deadline is this key's, not the one of the call that made the connection (findings #315)
        std::wstring name = pipe_name(L"replaced");
        HANDLE first = make_instance(name);
        std::thread engine([name, first] {
            std::thread next;
            if (wait_client(first, 6000) && read_request(first, 6000)) {
                answer(first);
                HANDLE second = make_instance(name);
                next = std::thread([second] { serve(second, 0, 1); });  // (the new engine, answering at once)
                read_request(first, 9000);                              // (the next key's request: read, then gone)
            }
            drop(first);
            if (next.joinable()) next.join();
        });
        sz::EngineClient c(name);
        bool ok = call(c, s);
        check("an established connection: answered", ok && s < 0.5, s);
        Sleep(3000);  // (past the 2.5 s of the call that connected)
        ok = call(c, s);
        check("its engine gone 3 s later: reconnected and answered", ok && s < 0.5, s);
        engine.join();
    }
    {  // broken after 1.5 s of the first reply's wait, the next answering at once: reconnected within the deadline
        std::wstring name = pipe_name(L"dies");
        HANDLE first = make_instance(name);
        std::thread engine([name, first] { dies_then_next(name, first, 1500, 0); });
        sz::EngineClient c(name);
        bool ok = call(c, s);
        check("broken after 1.5 s, the next at once: reconnected and answered", ok && s >= 1.3 && s < 2.4, s);
        engine.join();
    }
    {  // broken after 1.5 s, the next answering 1.5 s late: given up at the key's 2.5 s, not 2.5 s after the reconnect
        std::wstring name = pipe_name(L"dies-late");
        HANDLE first = make_instance(name);
        std::thread engine([name, first] { dies_then_next(name, first, 1500, 1500); });
        sz::EngineClient c(name);
        bool ok = call(c, s);
        check("broken after 1.5 s, the next 1.5 s late: given up at the key's 2.5 s", !ok && s >= 2.3 && s < 3.0, s);
        engine.join();
    }
    {  // the pipe busy 1 s, the instance got broken at once, the next answering 2 s late: the busy wait counts in the
       // key's 2.5 s too - given up then
        std::wstring name = pipe_name(L"busy-dies");
        HANDLE first = make_instance(name);
        std::thread engine([name, first] {
            std::thread other([first] { serve(first, 1200, 1); });  // (the other program's request, answered once loaded)
            Sleep(1000);                                             // (loading: no second instance yet)
            dies_then_next(name, make_instance(name), 0, 2000);
            other.join();
        });
        sz::EngineClient other(name), c(name);
        std::thread taker([&other] {
            double t = 0;
            call(other, t);
        });
        Sleep(150);
        bool ok = call(c, s);
        check("busy 1 s, broken, the next 2 s late: given up at the key's 2.5 s", !ok && s >= 2.2 && s < 3.0, s);
        taker.join();
        engine.join();
    }
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
