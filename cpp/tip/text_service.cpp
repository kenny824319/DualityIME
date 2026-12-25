#include "text_service.h"

#include <InputScope.h>
#include <imm.h>
#include <shellapi.h>

#include <algorithm>


#include "appearance.h"
#include "globals.h"
#include "key_record.h"
#include "langbar.h"
#include "pipe.h"
#include "util.h"

namespace sz {

namespace {

constexpr ULONGLONG SHIFT_TAP_MS = 500;    // holding Shift longer than this is not a tap
constexpr ULONGLONG DOUBLE_CTRL_MS = 400;  // two Ctrl taps this close together: 框選查詢
constexpr ULONGLONG UNDO_MS = 15000;       // Shift+Backspace takes back text sent this long ago at most
constexpr WORD UNDO_MARK = VK_F24;         // sent after the Backspaces that delete it

// debugging: lines go to %TEMP%\dualityime_debug.log, only if that file exists. Never what is typed:
// sizes, positions and kinds only
void debug(const std::string& line) {
    wchar_t tmp[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, tmp)) return;
    std::wstring path = std::wstring(tmp) + L"dualityime_debug.log";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    FILE* f = _wfopen(path.c_str(), L"ab");
    if (!f) return;
    std::string l = line + "\n";
    fwrite(l.data(), 1, l.size(), f);
    fclose(f);
}

// The category manager without COM: CoCreateInstance fails in a thread whose COM is multithreaded (TIPCAP_COMLESS in
// dllmain.cpp), and what is typed would have no underline. TF_CreateCategoryMgr is msctf.dll's own, in no header or library
HRESULT create_category_mgr(ITfCategoryMgr** out) {
    using Fn = HRESULT(WINAPI*)(ITfCategoryMgr**);
    HMODULE msctf = GetModuleHandleW(L"msctf.dll");  // (loaded: it is what called us)
    auto fn = msctf ? reinterpret_cast<Fn>(GetProcAddress(msctf, "TF_CreateCategoryMgr")) : nullptr;
    if (fn) return fn(out);
    return CoCreateInstance(CLSID_TF_CategoryMgr, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(out));
}

bool down(int vk) { return (GetKeyState(vk) & 0x8000) != 0; }
bool is_numpad(WPARAM vk) { return vk >= VK_NUMPAD0 && vk <= VK_DIVIDE; }
bool printable(wchar_t ch) { return ch >= 0x20 && ch < 0x7f; }

std::wstring wide(const std::string& utf8) {
    ustr u = from_utf8(utf8);
    std::wstring w;
    for (char32_t c : u) {
        if (c >= 0x10000) {
            c -= 0x10000;
            w.push_back(static_cast<wchar_t>(0xD800 + (c >> 10)));
            w.push_back(static_cast<wchar_t>(0xDC00 + (c & 0x3FF)));
        } else {
            w.push_back(static_cast<wchar_t>(c));
        }
    }
    return w;
}

std::string narrow(const std::wstring& w) {
    ustr u;
    for (size_t i = 0; i < w.size(); ++i) {
        char32_t c = w[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < w.size()) c = 0x10000 + ((c - 0xD800) << 10) + (w[++i] - 0xDC00);
        u.push_back(c);
    }
    return to_utf8(u);
}

// UTF-16 offset of the code point at `index` (the engine counts code points)
int utf16_offset(const std::wstring& w, int index) {
    int pos = 0;
    for (int k = 0; k < index && pos < static_cast<int>(w.size()); ++k)
        pos += (w[pos] >= 0xD800 && w[pos] < 0xDC00) ? 2 : 1;
    return pos;
}

const char* special_of(WPARAM vk) {
    switch (vk) {
        case VK_BACK: return "BACK";
        case VK_DELETE: return "DEL";
        case VK_RETURN: return "ENTER";
        case VK_ESCAPE: return "ESC";
        case VK_LEFT: return "LEFT";
        case VK_RIGHT: return "RIGHT";
        case VK_UP: return "UP";
        case VK_DOWN: return "DOWN";
        case VK_HOME: return "HOME";
        case VK_END: return "END";
        case VK_PRIOR: return "PGUP";
        case VK_NEXT: return "PGDN";
        case VK_TAB: return "TAB";
    }
    return nullptr;
}

// One of our programs, from the app the user is typing in. That app may bring a window to the front;
// a program it starts may not unless it is given that right: lookup.exe's window opened behind the
// browser, never had the focus to close on losing it, and blocked every later lookup (2026-11-04).
// No error box if it fails (it would come up inside the app's key handling).
void run(const std::wstring& file, const std::wstring& args, int show) {
    std::wstring dir = module_dir(g_module);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    info.lpVerb = L"open";
    info.lpFile = file.c_str();
    info.lpParameters = args.empty() ? nullptr : args.c_str();
    info.lpDirectory = dir.c_str();
    info.nShow = show;
    if (ShellExecuteExW(&info) && info.hProcess) {
        AllowSetForegroundWindow(GetProcessId(info.hProcess));
        CloseHandle(info.hProcess);
    }
}

void open_settings() { run(module_dir(g_module) + L"settings.exe", L"", SW_SHOWNORMAL); }  // (the settings app)

void open_lookup() { run(module_dir(g_module) + L"lookup.exe", L"", SW_SHOWNORMAL); }

// ---- edit sessions ------------------------------------------------------------------------

class EditSession : public ITfEditSession {
public:
    explicit EditSession(std::function<void(TfEditCookie)> fn) : fn_(std::move(fn)) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_ITfEditSession) *ppv = static_cast<ITfEditSession*>(this);
        if (!*ppv) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs_); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG r = InterlockedDecrement(&refs_);
        if (!r) delete this;
        return r;
    }
    STDMETHODIMP DoEditSession(TfEditCookie ec) override {
        try {
            fn_(ec);
        } catch (...) {
        }
        return S_OK;
    }

private:
    LONG refs_ = 1;
    std::function<void(TfEditCookie)> fn_;
};

// ---- display attribute: the dotted underline under the text being typed -------------------

class AttributeInfo : public ITfDisplayAttributeInfo {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_ITfDisplayAttributeInfo) *ppv = static_cast<ITfDisplayAttributeInfo*>(this);
        if (!*ppv) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs_); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG r = InterlockedDecrement(&refs_);
        if (!r) delete this;
        return r;
    }
    STDMETHODIMP GetGUID(GUID* guid) override {
        *guid = GUID_AttrInput;
        return S_OK;
    }
    STDMETHODIMP GetDescription(BSTR* desc) override {
        *desc = SysAllocString(L"兩儀輸入法 組字中");
        return *desc ? S_OK : E_OUTOFMEMORY;
    }
    STDMETHODIMP GetAttributeInfo(TF_DISPLAYATTRIBUTE* attr) override {
        *attr = TF_DISPLAYATTRIBUTE{};
        attr->crText.type = TF_CT_NONE;
        attr->crBk.type = TF_CT_NONE;
        attr->lsStyle = TF_LS_DOT;
        attr->fBoldLine = FALSE;
        attr->crLine.type = TF_CT_NONE;
        attr->bAttr = TF_ATTR_INPUT;
        return S_OK;
    }
    STDMETHODIMP SetAttributeInfo(const TF_DISPLAYATTRIBUTE*) override { return E_NOTIMPL; }
    STDMETHODIMP Reset() override { return S_OK; }

private:
    LONG refs_ = 1;
};

class EnumAttributeInfo : public IEnumTfDisplayAttributeInfo {
public:
    explicit EnumAttributeInfo(int pos = 0) : pos_(pos) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IEnumTfDisplayAttributeInfo)
            *ppv = static_cast<IEnumTfDisplayAttributeInfo*>(this);
        if (!*ppv) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs_); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG r = InterlockedDecrement(&refs_);
        if (!r) delete this;
        return r;
    }
    STDMETHODIMP Clone(IEnumTfDisplayAttributeInfo** out) override {
        *out = new EnumAttributeInfo(pos_);
        return S_OK;
    }
    STDMETHODIMP Next(ULONG count, ITfDisplayAttributeInfo** info, ULONG* fetched) override {
        ULONG n = 0;
        while (n < count && pos_ < 1) {
            info[n++] = new AttributeInfo();
            ++pos_;
        }
        if (fetched) *fetched = n;
        return n == count ? S_OK : S_FALSE;
    }
    STDMETHODIMP Reset() override {
        pos_ = 0;
        return S_OK;
    }
    STDMETHODIMP Skip(ULONG count) override {
        pos_ = std::min<int>(1, pos_ + static_cast<int>(count));
        return pos_ >= 1 ? S_FALSE : S_OK;
    }

private:
    LONG refs_ = 1;
    int pos_;
};

}  // namespace

// ---- COM ------------------------------------------------------------------------------------

TextService::TextService() { DllAddRef(); }

TextService::~TextService() { DllRelease(); }

STDMETHODIMP TextService::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_ITfTextInputProcessor || riid == IID_ITfTextInputProcessorEx)
        *ppv = static_cast<ITfTextInputProcessorEx*>(this);
    else if (riid == IID_ITfThreadMgrEventSink)
        *ppv = static_cast<ITfThreadMgrEventSink*>(this);
    else if (riid == IID_ITfKeyEventSink)
        *ppv = static_cast<ITfKeyEventSink*>(this);
    else if (riid == IID_ITfCompositionSink)
        *ppv = static_cast<ITfCompositionSink*>(this);
    else if (riid == IID_ITfDisplayAttributeProvider)
        *ppv = static_cast<ITfDisplayAttributeProvider*>(this);
    else if (riid == IID_ITfCompartmentEventSink)
        *ppv = static_cast<ITfCompartmentEventSink*>(this);
    else if (riid == IID_ITfThreadFocusSink)
        *ppv = static_cast<ITfThreadFocusSink*>(this);
    else if (riid == IID_ITfTextLayoutSink)
        *ppv = static_cast<ITfTextLayoutSink*>(this);
    if (!*ppv) return E_NOINTERFACE;
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) TextService::AddRef() { return InterlockedIncrement(&refs_); }

STDMETHODIMP_(ULONG) TextService::Release() {
    LONG r = InterlockedDecrement(&refs_);
    if (!r) delete this;
    return r;
}

// ---- activation -------------------------------------------------------------------------------

STDMETHODIMP TextService::Activate(ITfThreadMgr* tm, TfClientId id) { return ActivateEx(tm, id, 0); }

STDMETHODIMP TextService::ActivateEx(ITfThreadMgr* tm, TfClientId id, DWORD) {
    try {
        thread_mgr_ = tm;
        client_id_ = id;
        {
            wchar_t path[MAX_PATH * 2];
            DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
            std::wstring p(path, n);
            app_ = lower(narrow(p.substr(p.find_last_of(L"\\/") + 1)));
            exe_path_ = p;
            CharLowerBuffW(exe_path_.data(), static_cast<DWORD>(exe_path_.size()));
        }
        ComPtr<ITfSource> source;
        if (SUCCEEDED(tm->QueryInterface(IID_PPV_ARGS(&source)))) {
            source->AdviseSink(IID_ITfThreadMgrEventSink, static_cast<ITfThreadMgrEventSink*>(this), &tm_cookie_);
            source->AdviseSink(IID_ITfThreadFocusSink, static_cast<ITfThreadFocusSink*>(this), &focus_cookie_);
        }
        ComPtr<ITfKeystrokeMgr> keys;
        if (SUCCEEDED(tm->QueryInterface(IID_PPV_ARGS(&keys))))
            keys->AdviseKeyEventSink(client_id_, static_cast<ITfKeyEventSink*>(this), TRUE);
        ComPtr<ITfCategoryMgr> cats;
        if (SUCCEEDED(create_category_mgr(&cats)))
            cats->RegisterGUID(GUID_AttrInput, &attr_atom_);
        // keyboard on, Chinese
        english_ = false;
        set_compartment(GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, TRUE);
        set_compartment(GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION, TF_CONVERSIONMODE_NATIVE);
        advise_compartment(GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, openclose_cookie_, true);
        advise_compartment(GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION, conversion_cookie_, true);
        button_.Attach(new LangBarButton(this));
        ComPtr<ITfLangBarItemMgr> bar;
        if (SUCCEEDED(tm->QueryInterface(IID_PPV_ARGS(&bar))))
            button_added_ = SUCCEEDED(bar->AddItem(button_.Get()));
        // the settings, and the engine warmed up before the first key
        Json reply;
        Json req = Json::object();
        req["op"] = Json("state");
        if (ask(req, reply)) read_reply(reply);
        // 開啟時的模式 (a setting): English from the start if so
        if (cfg_.start_mode == "english") {
            english_ = true;
            update_mode_ui();
        } else if ((cfg_.start_mode == "ja_only" || cfg_.start_mode == "ja_mixed") && cfg_.ja_enabled) {
            japanese_ = true;  // 日文 (#36): 純日文 or 中日混打 from the start
            ja_mixed_ = cfg_.start_mode == "ja_mixed";
            update_mode_ui();
        }
        activated_at_ = GetTickCount();
        // switched to while a document has the focus: that is the first focus
        ComPtr<ITfDocumentMgr> focused;
        first_focus_at_ = SUCCEEDED(tm->GetFocus(&focused)) && focused ? GetTickCount() : 0;
        debug("activate: " + app_ + " start=" + cfg_.start_mode);
    } catch (...) {
    }
    return S_OK;
}

STDMETHODIMP TextService::Deactivate() {
    try {
        if (composition_ && comp_context_) {
            ComPtr<ITfContext> ctx = comp_context_;
            ComPtr<ITfComposition> comp = composition_;  // (not the member: reset below, see leave_field)
            edit(ctx.Get(), [comp](TfEditCookie ec) { comp->EndComposition(ec); });  // what is on screen stays
        }
        composition_.Reset();
        comp_context_.Reset();
        away_doc_.Reset();
        watch_layout(nullptr);
        reset_engine();
        hide_ui();
        if (thread_mgr_) {
            ComPtr<ITfSource> source;
            if (SUCCEEDED(thread_mgr_->QueryInterface(IID_PPV_ARGS(&source)))) {
                if (tm_cookie_ != TF_INVALID_COOKIE) source->UnadviseSink(tm_cookie_);
                if (focus_cookie_ != TF_INVALID_COOKIE) source->UnadviseSink(focus_cookie_);
            }
            ComPtr<ITfKeystrokeMgr> keys;
            if (SUCCEEDED(thread_mgr_->QueryInterface(IID_PPV_ARGS(&keys)))) keys->UnadviseKeyEventSink(client_id_);
            advise_compartment(GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, openclose_cookie_, false);
            advise_compartment(GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION, conversion_cookie_, false);
            if (button_ && button_added_) {
                ComPtr<ITfLangBarItemMgr> bar;
                if (SUCCEEDED(thread_mgr_->QueryInterface(IID_PPV_ARGS(&bar)))) bar->RemoveItem(button_.Get());
            }
        }
        if (button_) button_->detach();
        button_.Reset();
        button_added_ = false;
        tm_cookie_ = focus_cookie_ = TF_INVALID_COOKIE;
        sent_range_.Reset();
        sent_context_.Reset();
        cand_win_.reset();
        hint_win_.reset();
        tip_win_.reset();
        mode_win_.reset();
        notice_win_.reset();
        keyboard_.reset();
        thread_mgr_.Reset();
        client_id_ = TF_CLIENTID_NULL;
    } catch (...) {
    }
    return S_OK;
}

// ---- focus --------------------------------------------------------------------------------

STDMETHODIMP TextService::OnSetFocus(ITfDocumentMgr* focus, ITfDocumentMgr* prev) {
    try {
        if (focus && !first_focus_at_) first_focus_at_ = GetTickCount();
        bool same_doc = false;  // (for the log only)
        BOOL here = FALSE;
        if (!focus && composition_ && comp_context_) {
            // the focus goes nowhere for a moment: Excel moving from a selected cell into editing it gives it
            // straight back to the same document. Keep the composition (like the Microsoft IME) until we know
            // (not when this thread has lost the focus: the user went to another program, whichever of
            // OnKillThreadFocus and this comes first)
            ComPtr<ITfDocumentMgr> doc;
            same_doc = SUCCEEDED(comp_context_->GetDocumentMgr(&doc)) && doc && doc.Get() == prev;
            if (same_doc && thread_mgr_ && SUCCEEDED(thread_mgr_->IsThreadFocus(&here)) && here) {
                away_doc_ = prev;
                hide_ui();
                debug("focus: away while composing");
                return S_OK;
            }
        }
        if (away_doc_) {
            bool back = focus && focus == away_doc_.Get() && composition_ && comp_context_;
            away_doc_.Reset();
            if (back) {
                debug("focus: back to the same document, the composition goes on");
                last_end_ok_ = last_tip_ok_ = last_comp_ok_ = false;  // the text may be in another window now (cell -> editor)
                ComPtr<ITfContext> c = comp_context_;
                edit(c.Get(), [this, c](TfEditCookie ec) {
                    if (composition_) place_ui(ec, c.Get());
                }, false);
                return S_OK;
            }
        }
        if (composition_)
            debug(std::string("focus: composing, ends here: focus=") + (!focus ? "none" : focus == prev ? "same" : "other") +
                  " same_doc=" + (same_doc ? "1" : "0") + " thread_focus=" + (here ? "1" : "0"));
        leave_field();
    } catch (...) {
    }
    return S_OK;
}

void TextService::leave_field() {
    away_doc_.Reset();
    if (composition_ && comp_context_) {
        ComPtr<ITfContext> ctx = comp_context_;
        // (the composition itself, not the member: a session TSF puts off runs after the member is reset below,
        // and the text would stay underlined in the document - /code-review 2026-11-13)
        ComPtr<ITfComposition> comp = composition_;
        edit(ctx.Get(), [comp](TfEditCookie ec) { comp->EndComposition(ec); });
        composition_.Reset();
        comp_context_.Reset();
        reset_engine();
    } else if (state_.symbol_page >= 0 || state_.fill_open) {
        close_symbols();  // (opened with nothing typed: no composition to end)
    }
    sent_range_.Reset();
    sent_context_.Reset();
    hide_ui();
}

STDMETHODIMP TextService::OnKillThreadFocus() {
    try {
        HWND fg = GetForegroundWindow();
        bool ours = fg && GetWindowThreadProcessId(fg, nullptr) == GetCurrentThreadId();
        debug(std::string("focus: thread focus lost, away=") + (away_doc_ ? "1" : "0") + " composing=" +
              (composition_ ? "1" : "0") + " foreground=" + (ours ? "ours" : "other"));
        if (away_doc_) leave_field();  // the user went to another program while the focus was nowhere
        hide_ui();
        if (state_.symbol_page >= 0 || state_.fill_open) close_symbols();  // the user went to another window
    } catch (...) {
    }
    return S_OK;
}

STDMETHODIMP TextService::OnCompositionTerminated(TfEditCookie, ITfComposition*) {
    // the app ended it (a click elsewhere...): start over
    try {
        debug(std::string("composition: ended by the app, away=") + (away_doc_ ? "1" : "0"));
        away_doc_.Reset();
        composition_.Reset();
        comp_context_.Reset();
        reset_engine();
        hide_ui();
    } catch (...) {
    }
    return S_OK;
}

void TextService::reset_engine() {
    Json req = Json::object();
    req["op"] = Json("reset");
    Json reply;
    if (ask(req, reply)) read_reply(reply);
    else state_ = State{};
}

// ---- keys -------------------------------------------------------------------------------------

// Every key event passing here goes into the key record every program shares (#73: keys::note, one write; a key's
// down comes through OnTestKeyDown and, when eaten, OnKeyDown again - the same record twice is harmless)
STDMETHODIMP TextService::OnTestKeyDown(ITfContext* ctx, WPARAM wp, LPARAM lp, BOOL* eaten) {
    *eaten = FALSE;
    try {
        keys::note(static_cast<unsigned>(wp), true);
        // (a 訊息提示 goes at the next key - Ctrl, Shift, Alt alone are not one: Ctrl+, again keeps it, #73)
        if (notice_win_ && wp != notice_key_ && wp != VK_CONTROL && wp != VK_SHIFT && wp != VK_MENU)
            notice_win_->hide();
        *eaten = test_key_down(ctx, wp, lp);
    } catch (...) {
    }
    return S_OK;
}

STDMETHODIMP TextService::OnKeyDown(ITfContext* ctx, WPARAM wp, LPARAM lp, BOOL* eaten) {
    *eaten = FALSE;
    try {
        keys::note(static_cast<unsigned>(wp), true);
        *eaten = key_down(ctx, wp, lp);
    } catch (...) {
    }
    return S_OK;
}

STDMETHODIMP TextService::OnTestKeyUp(ITfContext*, WPARAM wp, LPARAM, BOOL* eaten) {
    *eaten = FALSE;  // key-ups go on to the app (an eaten Shift-up left apps thinking Shift was held)
    try {
        keys::note(static_cast<unsigned>(wp), false);
        key_up(wp);
    } catch (...) {
    }
    return S_OK;
}

STDMETHODIMP TextService::OnKeyUp(ITfContext*, WPARAM wp, LPARAM, BOOL* eaten) {
    *eaten = FALSE;
    try {
        keys::note(static_cast<unsigned>(wp), false);
        key_up(wp);
    } catch (...) {
    }
    return S_OK;
}

bool TextService::other_modifier() const {
    // Ctrl+Shift / Alt+Shift switch keyboards, Win+Shift+S takes a screenshot...: no Shift tap
    return down(VK_CONTROL) || down(VK_MENU) || down(VK_LWIN) || down(VK_RWIN);
}

// "Ctrl+Shift+F", "Ctrl+F1", "Alt+Shift+S": the key (A-Z, 0-9, F1-F12) and its modifiers; false if it is none of those
static bool parse_hotkey(const std::string& text, UINT& vk, bool& ctrl, bool& alt, bool& shift) {
    vk = 0;
    ctrl = alt = shift = false;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t plus = text.find('+', pos);
        std::string part = text.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos);
        pos = plus == std::string::npos ? text.size() + 1 : plus + 1;
        if (part == "Ctrl") ctrl = true;
        else if (part == "Alt") alt = true;
        else if (part == "Shift") shift = true;
        else if (vk) return false;  // (two keys)
        else if (part.size() == 1 && ((part[0] >= 'A' && part[0] <= 'Z') || (part[0] >= '0' && part[0] <= '9')))
            vk = static_cast<UINT>(part[0]);
        else if (part.size() >= 2 && part.size() <= 3 && part[0] == 'F') {
            int n = std::atoi(part.c_str() + 1);
            if (n < 1 || n > 12) return false;
            vk = VK_F1 + n - 1;
        } else {
            return false;
        }
    }
    if (alt && !ctrl && vk == VK_F4) return false;  // (Alt+F4 closes the window: never ours, as Settings.cs HotkeyProblem)
    if (ctrl && !alt && !shift && std::string("CVXZYAS").find(static_cast<char>(vk)) != std::string::npos)
        return false;  // (copy, paste, cut, undo, redo, select all, save: every program's, as HotkeyProblem)
    return vk != 0 && (ctrl || alt);
}

bool TextService::is_script_key(WPARAM vk) const {
    // 簡體輸出 (#32): only when the user ticked 快捷鍵, the key with exactly its modifiers
    return cfg_.simplified_hotkey && cfg_.script_vk && vk == cfg_.script_vk && down(VK_CONTROL) == cfg_.script_ctrl &&
           down(VK_MENU) == cfg_.script_alt && down(VK_SHIFT) == cfg_.script_shift && !down(VK_LWIN) && !down(VK_RWIN);
}

bool TextService::is_hotkey(const Settings::Hotkey& k, WPARAM vk) const {
    return k.vk && vk == k.vk && down(VK_CONTROL) == k.ctrl && down(VK_MENU) == k.alt && down(VK_SHIFT) == k.shift &&
           !down(VK_LWIN) && !down(VK_RWIN);
}

const char* TextService::ja_key(WPARAM vk) const {
    // 日文 (#36): only with 日文輸入 on (off: every one of them is the app's); the kana locks only on the Japanese side
    if (!cfg_.ja_enabled) return nullptr;
    if (is_hotkey(cfg_.ja_switch, vk)) return "switch";
    if (!japanese_) return nullptr;
    if (is_hotkey(cfg_.ja_hira, vk)) return "hira";
    if (is_hotkey(cfg_.ja_kata, vk)) return "kata";
    if (is_hotkey(cfg_.ja_auto, vk)) return "auto";
    return nullptr;
}

namespace {
ComPtr<ITfContext> focused_context(ITfThreadMgr* tm);  // (below: the context with the focus)
}  // namespace

void TextService::switch_side(ITfContext* ctx) {
    // 中文／日文切換 (#36): what is typed on the side left is sent first; each side keeps its own mode (英 stays 英)
    if (state_.symbol_page >= 0 || state_.fill_open) close_symbols();
    Json req = Json::object();
    if (japanese_) {
        if (ja_mixed_ && !state_.composition.empty()) {  // (中日混打's text is the Chinese composer's: sent first)
            Json flush = Json::object();
            flush["op"] = Json("flush");
            flush["esc"] = Json(false);
            call(ctx, flush);
        }
        req["op"] = Json("ja_flush");  // (the kana lock goes back to 自動 there)
        call(ctx, req);
        japanese_ = false;
    } else {
        if (!state_.composition.empty()) {
            req["op"] = Json("flush");
            req["esc"] = Json(false);
            call(ctx, req);
        }
        japanese_ = true;  // (in the Japanese side's last mode: 中日混打 the first time - 目標 9)
    }
    update_mode_ui();
    show_mode(japanese_ ? (ja_mixed_ ? L"中日" : L"日") : english_ ? L"英" : L"中");
}

void TextService::toggle_ja_mode() {
    // Shift on the Japanese side (目標 9): 中日混打 <-> 純日文, what is typed in the mode left sent first
    ComPtr<ITfContext> ctx = comp_context_ ? comp_context_ : focused_context(thread_mgr_.Get());
    if (state_.symbol_page >= 0 || state_.fill_open) close_symbols();
    if (!state_.composition.empty() && ctx) {
        Json req = Json::object();
        if (ja_mixed_) {  // (the Chinese composer's text)
            req["op"] = Json("flush");
            req["esc"] = Json(false);
        } else {  // (the Japanese composer's: sent as the screen shows it, the list closed first - findings #163)
            req["op"] = Json("ja_flush");
            req["keep_lock"] = Json(true);  // (the kana lock holds in both modes)
        }
        call(ctx.Get(), req);
    }
    ja_mixed_ = !ja_mixed_;
    if (button_) button_->update();
    show_mode(ja_mixed_ ? L"中日" : L"日");
}

bool TextService::is_width_key(WPARAM vk) const {
    // Shift+Space switches 全形／半形
    return vk == VK_SPACE && down(VK_SHIFT) && !other_modifier();
}

bool TextService::wants_undo(WPARAM) const {
    // Shift+Backspace right after text was sent: like the ASUS IME, nothing special
    // (the app deletes a character). undo() is kept for a setting later.
    return false;
}

bool TextService::direct(ITfContext* ctx) {
    // 遊戲中 Shift 交給遊戲 (#31): in a game keys go straight through - Shift too, often a game's own key (dash, a
    // skill: tapped, it switched to typing and the keys after it were composed, the game looked frozen) - unless
    // the focus is a text box: there the game is typed in like any program. Not while something is being typed,
    // the symbol keyboard or 快速填入 is open (it would stay on screen, nothing able to close it)
    if (!state_.composition.empty() || state_.symbol_page >= 0 || state_.fill_open) return false;
    return in_game() && !caret_here() && !tsf_text_box(ctx);
}

bool TextService::tsf_text_box(ITfContext* ctx) {
    // a text box of an app that talks TSF itself (Chromium: a game's launcher, LoL's client - no caret of Windows'
    // there, measured): a context not made for an older program (transitory) and not marked disabled or empty (a
    // page, no text box). A game's own screen goes through the older layer: transitory, so not one
    ComPtr<ITfContext> top;
    if (!ctx) {
        ComPtr<ITfDocumentMgr> doc;
        if (!thread_mgr_ || FAILED(thread_mgr_->GetFocus(&doc)) || !doc || FAILED(doc->GetTop(&top)) || !top) return false;
        ctx = top.Get();
    }
    // Chromium marks its text box transitory too, with "no hidden text" (TS_SS_NOHIDDENTEXT, 8): static 12 measured
    // in Chrome's search box; an older program's window (a game's screen) is transitory alone (4, WinForms measured)
    constexpr DWORD NO_HIDDEN_TEXT = 0x8;
    TF_STATUS status{};
    if (FAILED(ctx->GetStatus(&status))) return false;
    if ((status.dwStaticFlags & TF_SS_TRANSITORY) && !(status.dwStaticFlags & NO_HIDDEN_TEXT)) return false;
    ComPtr<ITfCompartmentMgr> mgr;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&mgr)))) return true;
    for (const GUID* g : {&GUID_COMPARTMENT_KEYBOARD_DISABLED, &GUID_COMPARTMENT_EMPTYCONTEXT}) {
        ComPtr<ITfCompartment> comp;
        VARIANT v;
        VariantInit(&v);
        if (SUCCEEDED(mgr->GetCompartment(*g, &comp)) && SUCCEEDED(comp->GetValue(&v)) && v.vt == VT_I4 && v.lVal)
            return false;
    }
    return true;
}

bool TextService::caret_here() const {
    // (a caret of this thread: a classic text box; a game's own chat box or Chromium's draw theirs - measured
    // 2026-11-13, docs/superpowers/items/31-game-shift.md)
    GUITHREADINFO gti{sizeof gti};
    return GetGUIThreadInfo(GetCurrentThreadId(), &gti) && gti.hwndCaret;
}

bool TextService::just_started() const {
    // this program started less than 2 minutes ago
    FILETIME created, exited, kernel, user, now;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return false;
    GetSystemTimeAsFileTime(&now);
    auto ticks = [](const FILETIME& f) { return (static_cast<ULONGLONG>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return ticks(now) - ticks(created) < 120ULL * 10000000;  // (100 ns units)
}

bool TextService::in_game() {
    if (!cfg_.game_keys) return false;
    ULONGLONG now = GetTickCount64();
    // the games Windows knows (Game Bar's list: HKCU\System\GameConfigStore\Children\*\MatchedExeFullPath).
    // Read on a key press, never on a timer: once, and again only while this program has just started
    // (Windows adds a game as it starts the first time): every 10 s for its first 2 minutes, then never
    if (!known_game_ && (!games_read_at_ || (now - games_read_at_ > 10000 && just_started()))) {
        games_read_at_ = now;
        HKEY root;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"System\\GameConfigStore\\Children", 0, KEY_READ, &root) == ERROR_SUCCESS) {
            wchar_t name[256];
            for (DWORD i = 0; !known_game_; ++i) {
                DWORD len = static_cast<DWORD>(std::size(name));
                if (RegEnumKeyExW(root, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                wchar_t exe[MAX_PATH * 2];
                DWORD size = sizeof(exe);
                if (RegGetValueW(root, name, L"MatchedExeFullPath", RRF_RT_REG_SZ, nullptr, exe, &size) != ERROR_SUCCESS) continue;
                CharLowerBuffW(exe, static_cast<DWORD>(wcslen(exe)));
                known_game_ = exe_path_ == exe;
            }
            RegCloseKey(root);
        }
        if (known_game_) debug("game mode: a game Windows knows: " + app_);
    }
    if (known_game_) return true;
    // a Direct3D program in exclusive full screen, and it is this one
    if (now - full_screen_at_ > 1000) {
        full_screen_at_ = now;
        QUERY_USER_NOTIFICATION_STATE q{};
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        full_screen_ = SUCCEEDED(SHQueryUserNotificationState(&q)) && q == QUNS_RUNNING_D3D_FULL_SCREEN &&
                       pid == GetCurrentProcessId();
    }
    return full_screen_;
}

wchar_t TextService::char_of(WPARAM vk, LPARAM lp) const {
    BYTE ks[256];
    if (!GetKeyboardState(ks)) return 0;
    ks[VK_CONTROL] = ks[VK_LCONTROL] = ks[VK_RCONTROL] = 0;
    ks[VK_MENU] = ks[VK_LMENU] = ks[VK_RMENU] = 0;
    wchar_t buf[4];
    UINT scan = (lp >> 16) & 0xFF;
    int n = ToUnicodeEx(static_cast<UINT>(vk), scan, ks, buf, 4, 0x4 /* keep the keyboard state */,
                        GetKeyboardLayout(0));
    return n == 1 ? buf[0] : 0;
}

bool TextService::no_text_field(ITfContext* ctx) {
    // Keys only go to the input method where text can be typed. Not when:
    // - no text field has the focus (an app that turned the input method off for a window,
    //   a game...): no document, or no context in it
    // - the focus is on a web page itself, not a text box (YouTube's J K L, Gmail's shortcuts,
    //   a password box): Chrome, Edge, Brave and Firefox mark that context disabled / empty
    // - the text is read-only
    // - a password box that only says so (see password_field)
    static std::string last;  // (debug: which kind of field, when it changes; never the keys)
    auto note = [](const std::string& kind) {
        if (kind != last) debug(kind);
        last = kind;
    };
    ComPtr<ITfContext> top;
    bool given = ctx != nullptr;
    if (!ctx) {
        ComPtr<ITfDocumentMgr> doc;
        if (!thread_mgr_ || FAILED(thread_mgr_->GetFocus(&doc)) || !doc) return note("no field: no document"), true;
        if (FAILED(doc->GetTop(&top)) || !top) return note("no field: no context"), true;
        ctx = top.Get();
    }
    int flags[2] = {0, 0};  // disabled, empty
    ComPtr<ITfCompartmentMgr> mgr;
    if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&mgr)))) {
        const GUID* guids[2] = {&GUID_COMPARTMENT_KEYBOARD_DISABLED, &GUID_COMPARTMENT_EMPTYCONTEXT};
        for (int k = 0; k < 2; ++k) {
            ComPtr<ITfCompartment> comp;
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(mgr->GetCompartment(*guids[k], &comp)) && SUCCEEDED(comp->GetValue(&v)) && v.vt == VT_I4)
                flags[k] = v.lVal;
        }
    }
    TF_STATUS status{};
    bool readonly = SUCCEEDED(ctx->GetStatus(&status)) && (status.dwDynamicFlags & TF_SD_READONLY);
    bool password = !flags[0] && !flags[1] && !readonly && password_field(ctx);
    note("field: given=" + std::to_string(given) + " disabled=" + std::to_string(flags[0]) + " empty=" +
         std::to_string(flags[1]) + " readonly=" + std::to_string(readonly) + " password=" +
         std::to_string(password) + " static=" + std::to_string(status.dwStaticFlags));
    return flags[0] || flags[1] || readonly || password;
}

bool TextService::password_field(ITfContext* ctx) {
    // A password box that says so (input scope IS_PASSWORD) but leaves the input method on
    // (some WinUI / UWP password boxes, apps that draw their own): nothing is composed or
    // learned there, like the Microsoft IME. Read at once or not at all: a session run later
    // would come after this key (then it counts as an ordinary field).
    bool password = false;
    auto* session = new EditSession([&](TfEditCookie ec) {
        TF_SELECTION sel{};
        ULONG n = 0;
        if (FAILED(ctx->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &n)) || !n || !sel.range) return;
        ComPtr<ITfRange> range;
        range.Attach(sel.range);
        ComPtr<ITfReadOnlyProperty> prop;
        // GUID_PROP_INPUTSCOPE (InputScope.h declares it; no library defines it), a property
        // the app gives (GetAppProperty), not one of the input methods' (GetProperty)
        static const GUID prop_input_scope = {0x1713dd5a, 0x68e7, 0x4a5b, {0x9a, 0xf6, 0x59, 0x2a, 0x59, 0x5c, 0x77, 0x8d}};
        if (FAILED(ctx->GetAppProperty(prop_input_scope, &prop)) || !prop) return;
        VARIANT v;
        VariantInit(&v);
        if (FAILED(prop->GetValue(ec, range.Get(), &v))) return;
        ComPtr<ITfInputScope> scope;
        if (v.vt == VT_UNKNOWN && v.punkVal && SUCCEEDED(v.punkVal->QueryInterface(IID_PPV_ARGS(&scope)))) {
            InputScope* scopes = nullptr;
            UINT count = 0;
            if (SUCCEEDED(scope->GetInputScopes(&scopes, &count)) && scopes) {
                password = std::find(scopes, scopes + count, IS_PASSWORD) != scopes + count;
                CoTaskMemFree(scopes);
            }
        }
        VariantClear(&v);
    });
    HRESULT hr_session = E_FAIL;
    ctx->RequestEditSession(client_id_, session, TF_ES_READ | TF_ES_SYNC, &hr_session);
    session->Release();
    return password;
}

bool TextService::test_key_down(ITfContext* ctx, WPARAM vk, LPARAM lp) {
    // (the same Ctrl+V seen again - OnTestKeyDown, then key_down running this first - takes the text read the first
    // time: no second read that another program holding the clipboard could fail, findings #432 #442)
    const bool same_paste = paste_ready_ && vk == 'V' && lp == paste_lp_;
    paste_ready_ = false;
    // a key while the focus is nowhere: not Excel's move into the cell (it is back before the next key),
    // so what was being typed ends there, as before
    if (away_doc_) leave_field();
    if (direct(ctx)) {
        shift_alone_ = false;  // (in a game, not in a text box: every key is the game's, a Shift tap too)
        return false;
    }
    if (!get_compartment(GUID_COMPARTMENT_KEYBOARD_OPENCLOSE)) return false;  // keyboard turned off
    ULONGLONG now = GetTickCount64();
    if (vk == VK_CONTROL && !down(VK_SHIFT) && !down(VK_MENU)) {
        if (!ctrl_alone_) {  // (not auto-repeat)
            ctrl_alone_ = true;
            ctrl_down_at_ = now;
        }
    } else {
        ctrl_alone_ = false;
        ctrl_tapped_at_ = 0;
    }
    if (undoing_) {
        if (vk == VK_BACK) return false;     // ours: let the app delete the sent text
        if (vk == UNDO_MARK) return true;    // all deleted: show the text again
    }
    if (wants_undo(vk)) return true;
    if (vk != VK_SHIFT) state_.can_undo = false;  // the caret may have moved on
    // a Shift tap (down and quickly up, nothing else pressed) switches Chinese/English
    if (vk == VK_SHIFT && cfg_.shift_toggle && !other_modifier()) {
        // ignore auto-repeat while Shift is held (lp bit 30: held already - also when the tap's start was the
        // game's: Shift held from a game's screen into its text box is no tap there)
        if (!shift_alone_ && !(lp & (1 << 30))) {
            shift_alone_ = true;
            shift_down_at_ = now;
        }
    } else {
        shift_alone_ = false;
    }
    // 簡體輸出's key (#32), in 中 and 英 modes - not on the Japanese side (簡體 does not apply to Japanese, and its reply
    // is the Chinese composer's: the Japanese text shown would be wiped, findings #155)
    if (is_script_key(vk) && !japanese_) return true;
    if (ja_key(vk)) return true;  // 日文 (#36): Ctrl+F2, and the kana locks on the Japanese side
    if (vk == VK_BACK && down(VK_CONTROL) && !down(VK_MENU) && !down(VK_SHIFT) && !en() && !pure_ja() &&
        (!state_.composition.empty() || (state_.symbol_page >= 0 && !cfg_.symbols_stay_open) || state_.fill_open)) {
        // (with 符號鍵盤選完不關 and nothing typed, Backspace is the program's below, #49: Ctrl+Backspace too - findings #207)
        // Ctrl+Backspace while typing (#86, a user's request): the engine deletes the run of English, digits and marks
        // before the caret back to the Chinese - with nothing typed, in 英 mode and in 純日文 it stays the program's.
        // Another key of a shortcut held makes it the program's, as Ctrl + a mark (lone_chord: a key stuck for the
        // keyboard state, #73, does not; one no input method saw go down does, and is named at the caret)
        if (lone_chord(vk)) return true;
        notice_key_ = vk;  // (the hint stays while this key repeats, as Ctrl + a mark's - findings #208)
        if (held_unseen_) stuck_key_hint(held_unseen_);
        return false;
    }
    if (down(VK_CONTROL) || down(VK_MENU)) {
        // Ctrl+V while typing (#107): the clipboard's text goes in at the caret, by the engine - an app pasting into the
        // text being typed puts it anywhere or nowhere (Chrome, Discord, Windows Terminal)
        if (same_paste || paste_key(ctx, vk)) {
            paste_ready_ = true;
            paste_lp_ = lp;
            return true;
        }
        // Ctrl + , . ; ' [ ] ...: their full-width marks, if that setting is on (not in 英 mode, nor
        // where nothing can be typed); every other combination is the app's shortcut (Ctrl+C, Alt+Tab...)
        bool mark = ctrl_punct_key(ctx, vk, lp);
        if (!mark && !held_unseen_) return false;  // (Ctrl+C and the like: nothing more looked at, as before)
    if (!mark) notice_key_ = vk;
        // (not on the Japanese side either: its marks come from the romaji table)
        bool here = !en() && !pure_ja() &&
                    !(state_.composition.empty() && state_.symbol_page < 0 && no_text_field(ctx));
        // (a key no input method saw go down kept it the program's: named at the caret - #73)
        if (!mark && here) stuck_key_hint(held_unseen_);
        return mark && here;
    }
    // (a Shift tap still switches Chinese/English there)
    if (state_.composition.empty() && state_.symbol_page < 0 && !state_.fill_open && no_text_field(ctx)) return false;
    if (is_width_key(vk) && !pure_ja()) return true;  // (Shift+Space in 純日文: a space, below - #155)
    bool composing = !state_.composition.empty();
    if (pure_ja()) {
        // 日文 (#36): every key while Japanese is being typed (F6 / F7 / F8 only with their setting: off, they stay
        // the app's - a key eaten here never reaches an app typing through the IMM32 layer); with nothing typed the
        // printable keys (a space too: a full-width one)
        if (composing) return vk != VK_SHIFT && !(vk >= VK_F6 && vk <= VK_F8 && !cfg_.ja_fkeys);
        if (is_numpad(vk)) return false;
        wchar_t c = char_of(vk, lp);
        return printable(c) && c != L'`';  // (` with nothing typed is the app's: no symbol keyboard here - #157)
    }
    if (en()) {
        // text typed before switching still has to go out: the next key does it;
        // in 全形 mode every character is ours to type in full width
        return vk != VK_SHIFT && (composing || (cfg_.full_width && printable(char_of(vk, lp))));
    }
    // every key means a symbol while the keyboard is up - but with 符號鍵盤選完不關 (#49) Backspace with nothing typed
    // is the app's (it deletes the symbol just sent; the engine says "not handled"): an app typing through the IMM32
    // layer never got the key once it was eaten here, whatever OnKeyDown said after (e2e 2026-11-22: ※—… for ※…)
    if (state_.symbol_page >= 0) return vk != VK_SHIFT && !(vk == VK_BACK && cfg_.symbols_stay_open && !composing);
    if (state_.fill_open) return vk != VK_SHIFT;          // ...and every key is 快速填入's while it is up (#21)
    if (composing) return vk != VK_SHIFT;
    if (is_numpad(vk)) return false;  // numpad always types plain digits
    wchar_t ch = char_of(vk, lp);
    if (ch == L' ') return cfg_.space == "full" || cfg_.full_width;  // a full-width space is ours to type
    return printable(ch);
}

bool TextService::ctrl_punct_key(ITfContext* ctx, WPARAM vk, LPARAM lp) {
    // the keys with a Chinese mark: the engine's PUNCT_KEYS and PUNCT (engine/composer.py)
    static const wchar_t KEYS[] = L",.;<>?!:\"'[]{}()\\|_^";
    // ...but in a terminal Ctrl + [ ] \ ^ _ are control characters (Ctrl+[ is Esc, Ctrl+] telnet's escape)
    static const wchar_t CONTROL_KEYS[] = L"[]\\^_";
    held_unseen_ = 0;
    if (!cfg_.ctrl_punct || !down(VK_CONTROL) || down(VK_MENU)) return false;
    wchar_t ch = ctrl_mark_char(vk, lp);
    if (!ch || !wcschr(KEYS, ch)) return false;
    if (wcschr(CONTROL_KEYS, ch) && in_terminal(ctx)) return false;
    return lone_chord(vk);
}

namespace {
// The clipboard's text (CF_UNICODETEXT), or nothing: no text there (a picture, files) or the clipboard held by another
// program right now
bool clipboard_text(std::wstring& out) {
    out.clear();
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(nullptr)) return false;
    bool ok = false;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            size_t cap = GlobalSize(h) / sizeof(wchar_t), n = 0;
            while (n < cap && p[n]) ++n;  // (the text ends at its 0, or at the memory's end)
            out.assign(p, n);
            ok = true;
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return ok && !out.empty();
}

// Programs with a terminal of their own in a window like a web page's (VS Code...: the class tells no terminal): several
// lines pasted there stay theirs, as in 3.3.1 (#107 findings #373, the user 2026-11-30: 「多行維持 3.3.1」) - the input
// method sending them would run each line as a command, skipping the terminal's warning. This process's own file name:
// the input method runs inside the program
bool embeds_terminal() {
    static const wchar_t* const APPS[] = {L"code.exe", L"code - insiders.exe", L"cursor.exe", L"windsurf.exe",
                                          L"vscodium.exe", L"codium.exe"};
    wchar_t path[MAX_PATH] = L"";
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    for (auto* app : APPS)
        if (_wcsicmp(name, app) == 0) return true;
    return false;
}
}  // namespace

bool TextService::paste_key(ITfContext* ctx, WPARAM vk) {
    // Ctrl+V alone (not Ctrl+Shift+V, nor with Alt or another key of a shortcut held) while Chinese is being typed, the
    // symbol keyboard and 快速填入 closed: the engine puts the clipboard's text in (one line of up to 500 characters) or
    // sends what is before the caret with it (more) - #107, the user 2026-11-29. Several lines in a terminal stay the
    // terminal's: it pastes them itself (it warns first; a line break there is Enter). No text: the app's, as ever
    if (vk != 'V' || !down(VK_CONTROL) || down(VK_MENU) || down(VK_SHIFT) || down(VK_LWIN) || down(VK_RWIN)) return false;
    if (en() || pure_ja() || state_.composition.empty() || state_.symbol_page >= 0 || state_.fill_open) return false;
    if (!lone_chord(vk)) return false;
    if (!clipboard_text(paste_text_)) return false;
    bool lines = paste_text_.find_first_of(L"\r\n") != std::wstring::npos;
    if (lines && (in_terminal(ctx) || embeds_terminal())) return false;
    return true;
}

wchar_t TextService::ctrl_mark_char(WPARAM vk, LPARAM lp) {
    // #112 (the user 2026-11-30: Ctrl+1 went to the browser, no ！): Ctrl + 1 6 9 0 of the row of digits - not the
    // number pad - without Shift type what Ctrl + Shift + them does (！……（）); any other key its own character
    if (!down(VK_SHIFT)) {
        if (vk == '1') return L'!';
        if (vk == '6') return L'^';
        if (vk == '9') return L'(';
        if (vk == '0') return L')';
    }
    return char_of(vk, lp);
}

bool TextService::lone_chord(WPARAM vk) {
    // (Ctrl + a mark, ctrl_punct_key, and Ctrl+Backspace while typing, #86: the one check of both)
    // only Ctrl (and Shift) with the one key: a key of a shortcut held as well (Win, Caps Lock, Esc, F1-F24,
    // the arrows...) makes it some program's shortcut (Win+Ctrl+, , Ctrl+CapsLock+.). A key of typing still
    // held - a letter, a digit, a mark, space: the one before, not let go yet when typing fast - does not:
    // Ctrl+[ then Ctrl+] typed quickly gave 「 alone, and the ] went to the program (#46, Issue #6). Only real
    // keys count: the keyboard state can show a key code no key sends as held for good (0xF1, one of the
    // Japanese IME's, on a machine with it installed), which turned the setting off everywhere
    // (keys::shortcut_key, key_record.h: the one list, the record keeps the same keys but the number pad's)
    // ...and a key held only for the keyboard state is not held either (#73, 2026-11-25: Insert's key-up went
    // missing and Ctrl + a mark was every program's shortcut until Insert was tapped there): the key record every
    // program's input method writes (key_record.h) shows it let go (another program saw the key-up) or pressed more
    // than 10 s ago and never let go (stuck: a real chord is not held that long). A key no input method saw go down
    // still counts as held, as before - Win is often one, and Win+Ctrl+, stays the program's - and is named at the
    // caret, so the user knows to tap it
    held_unseen_ = 0;
    BYTE ks[256];
    if (!GetKeyboardState(ks)) return false;
    for (int k = 0; k < 256; ++k) {
        if (!(ks[k] & 0x80) || k == static_cast<int>(vk) || !keys::shortcut_key(static_cast<unsigned>(k))) continue;
        keys::Seen s = keys::seen(static_cast<unsigned>(k));
        if (s == keys::Seen::Released || s == keys::Seen::Stuck) continue;
        // (named only if the record keeps such a key: a number pad key is never in it, so None says nothing - #126)
        if (s == keys::Seen::None && keys::recorded(static_cast<unsigned>(k)) && !(k >= VK_LWIN && k <= VK_APPS))
            held_unseen_ = static_cast<unsigned>(k);
        return false;
    }
    return true;
}

void TextService::stuck_key_hint(unsigned vk) {
    if (vk >= 256) return;
    ULONGLONG now = GetTickCount64();
    if (hinted_at_[vk] && now - hinted_at_[vk] < 60000) return;
    hinted_at_[vk] = now;
    // the key's name as Windows gives it ("Insert", "F13"): an extended key's scan code comes with E0
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    LONG lp = static_cast<LONG>((sc & 0xFF) << 16);
    if ((sc & 0xFF00) == 0xE000) lp |= 1 << 24;
    wchar_t name[64];
    int n = sc ? GetKeyNameTextW(lp, name, 64) : 0;
    show_mode((n > 0 ? std::wstring(name, n) : std::wstring(L"有個鍵")) + L" 沒有放開", true);
}

bool TextService::key_down(ITfContext* ctx, WPARAM vk, LPARAM lp) {
    if (japanese_ && ja_mixed_ && !cfg_.ja_enabled) {
        // (日文輸入 turned off in the settings while in 中日混打: back to Chinese - the engine reads no romaji now)
        japanese_ = false;
        update_mode_ui();
        show_mode(english_ ? L"英" : L"中");
    }
    if (!test_key_down(ctx, vk, lp)) return false;
    // ` held down: Windows repeats it; with the symbol keyboard up a second ` would type a ` (` then Space,
    // held or not, opens 快速填入 - #21)
    if (vk == VK_OEM_3 && (lp & 0x40000000) && state_.symbol_page >= 0) return true;
    if (is_script_key(vk) && !japanese_) {  // 簡體輸出 (#32): Traditional <-> Simplified, in 中 and 英 modes
        if (lp & 0x40000000) return true;  // (held down: once)
        Json req = Json::object();
        req["op"] = Json("simplified");
        call(ctx, req);
        show_mode(cfg_.simplified ? L"簡" : L"繁");
        return true;
    }
    if (const char* jk = ja_key(vk)) {  // 日文 (#36)
        if (lp & 0x40000000) return true;  // (held down: once)
        std::string which = jk;
        if (which == "switch") {
            switch_side(ctx);
            return true;
        }
        Json req = Json::object();
        req["op"] = Json("ja_kana");
        req["lock"] = Json(which);
        call(ctx, req);
        if (button_) button_->update();  // (the taskbar's icon: ア while katakana is locked)
        show_mode(which == "hira" ? L"あ" : which == "kata" ? L"ア" : L"自動");
        return true;
    }
    if (paste_ready_) {  // Ctrl+V while typing (#107): the clipboard's text test_key_down just read (findings #432)
        paste_ready_ = false;
        Json req = Json::object();
        req["op"] = Json("paste");
        req["text"] = Json(narrow(paste_text_));
        call(ctx, req);
        return true;
    }
    if (ctrl_punct_key(ctx, vk, lp)) {
        // (it sends a mark at the caret: 接續前文選字's context checked first, or the mark would pass the next check, #37)
        if (state_.composition.empty()) check_context(ctx);
        Json req = Json::object();
        req["op"] = Json("ctrl_punct");
        req["ch"] = Json(narrow(std::wstring(1, ctrl_mark_char(vk, lp))));
        call(ctx, req);
        return true;
    }
    if (undoing_ && vk == UNDO_MARK) {
        undoing_ = false;
        sync(ctx, L"");
        return true;
    }
    if (wants_undo(vk)) return undo(ctx) || undo_by_keys();
    if (vk == VK_BACK && down(VK_SHIFT))
        debug("no undo: can_undo=" + std::to_string(state_.can_undo) + " range=" + std::to_string(sent_range_ != nullptr) +
              " composing=" + std::to_string(!state_.composition.empty()));
    Json req = Json::object();
    if (is_width_key(vk) && !pure_ja()) {
        req["op"] = Json("full_width");
        call(ctx, req);
        show_mode(cfg_.full_width ? L"全形" : L"半形");
        return true;
    }
    wchar_t ch = char_of(vk, lp);
    if (pure_ja()) {  // 純日文 (#36): to the engine's Japanese composer
        // (a new sentence: is what was sent still before the caret? else its context goes - #37, findings #177)
        if (state_.composition.empty()) check_context(ctx);
        req["op"] = Json("key");
        req["ja"] = Json(true);
        bool shift = down(VK_SHIFT);
        const char* special = special_of(vk);
        if (vk == VK_LEFT && shift)
            special = "SLEFT";
        else if (vk == VK_RIGHT && shift)
            special = "SRIGHT";
        else if (vk == VK_F6 || vk == VK_F7 || vk == VK_F8)
            special = vk == VK_F6 ? "F6" : vk == VK_F7 ? "F7" : "F8";
        else if (vk == VK_TAB && shift)
            special = "STAB";
        if (special)
            req["special"] = Json(std::string(special));
        else if (printable(ch))
            req["ch"] = Json(narrow(std::wstring(1, ch)));
        else
            return !state_.composition.empty();  // swallow other keys mid-composition
        bool handled = call(ctx, req);
        if (state_.ja_off) {
            // (日文輸入 turned off in the settings, or no data: what was typed went out; back to Chinese, and this key
            // typed there - it was eaten already, an app typing through the IMM32 layer never gets it, findings #156)
            japanese_ = false;
            update_mode_ui();
            show_mode(english_ ? L"英" : L"中");
            return key_down(ctx, vk, lp);
        }
        return handled;
    }
    if (en()) {
        // first key after switching to English with text still being typed:
        // send that text, plus the character of this key
        if (state_.composition.empty()) check_context(ctx);  // (a full-width character sent: as ctrl_punct, #37)
        req["op"] = Json("flush");
        req["esc"] = Json(vk == VK_ESCAPE);
        if (vk != VK_RETURN && printable(ch)) req["ch"] = Json(narrow(std::wstring(1, ch)));
        call(ctx, req);
        return true;
    }
    bool picking = !state_.candidates.empty() && vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9;
    if (is_numpad(vk) && !picking && !state_.composition.empty() && printable(ch)) {
        // numpad keys join the text being typed (as themselves, never zhuyin);
        // with the candidate list up, its digits pick like the top-row ones
        req["op"] = Json("literal");
        req["ch"] = Json(narrow(std::wstring(1, ch)));
        call(ctx, req);
        return true;
    }
    if (state_.composition.empty()) check_context(ctx);  // (a new sentence: 接續前文選字's context still there? #37)
    const char* special = special_of(vk);
    req["op"] = Json("key");
    if (special) {
        req["special"] = Json(std::string(vk == VK_TAB && down(VK_SHIFT)     ? "STAB"
                                          : vk == VK_BACK && down(VK_CONTROL) ? "CTRL_BACK"  // (#86)
                                                                              : special));
    } else if (printable(ch)) {
        req["ch"] = Json(narrow(std::wstring(1, ch)));
        req["caps"] = Json((GetKeyState(VK_CAPITAL) & 1) != 0);
    } else {
        return !state_.composition.empty();  // swallow other keys mid-composition
    }
    return call(ctx, req);
}

void TextService::key_up(WPARAM vk) {
    ULONGLONG now = GetTickCount64();
    // switch right here and let the Shift key-up go on to the app
    if (vk == VK_SHIFT && shift_alone_ && now - shift_down_at_ < SHIFT_TAP_MS && !other_modifier()) {
        shift_alone_ = false;
        // (in a game only in a text box: elsewhere there it is the game's key, see direct; on the Japanese side Shift
        // switches 中日混打 <-> 純日文 - #36 目標 9)
        if (japanese_) toggle_ja_mode(); else toggle_mode();
    }
    shift_alone_ = false;
    if (vk == VK_CONTROL && ctrl_alone_ && cfg_.lookup) {
        if (now - ctrl_down_at_ < SHIFT_TAP_MS) {
            if (ctrl_tapped_at_ && now - ctrl_tapped_at_ < DOUBLE_CTRL_MS) {
                ctrl_tapped_at_ = 0;
                open_lookup();
            } else {
                ctrl_tapped_at_ = now;
            }
        }
    }
    ctrl_alone_ = false;
}

// ---- talking to the engine ---------------------------------------------------------------

bool TextService::ask(const Json& request, Json& reply) {
    return engine_.call(request, reply) && reply.is_object() && !reply.get("error");
}

void TextService::read_reply(const Json& r) {
    auto str = [&](const char* k) {
        auto* v = r.get(k);
        return v && v->is_string() ? v->as_string() : std::string();
    };
    auto num = [&](const char* k, int def) {
        auto* v = r.get(k);
        return v && v->is_number() ? static_cast<int>(v->as_number()) : def;
    };
    State s;
    s.composition = wide(str("composition"));
    s.cursor = utf16_offset(s.composition, num("cursor", 0));
    if (auto* c = r.get("candidates"); c && c->is_array())
        for (auto& item : c->items())
            if (item.is_string()) s.candidates.push_back(wide(item.as_string()));
    s.cand_index = num("cand_index", 0);
    s.cand_page = num("cand_page", 0);
    s.cand_pages = num("cand_pages", 1);
    if (std::string labels = str("cand_labels"); !labels.empty()) s.cand_labels = wide(labels);
    s.cand_per_line = std::max(1, num("cand_per_line", 1));
    if (auto* e = r.get("cand_expanded"); e && e->is_bool() && e->as_bool()) {
        s.cand_expanded = true;
        if (auto* g = r.get("cand_grid"); g && g->is_array())
            for (auto& item : g->items())
                if (item.is_string()) s.cand_grid.push_back(wide(item.as_string()));
        s.cand_grid_index = num("cand_grid_index", 0);
        s.cand_first = num("cand_first", 0);
    }
    s.hint = wide(str("hint"));
    s.zhuyin_tip = wide(str("zhuyin_tip"));
    s.zhuyin_tip_at = utf16_offset(s.composition, num("zhuyin_tip_at", 0));
    if (auto* rp = r.get("replacements"); rp && rp->is_array())
        for (auto& item : rp->items())
            if (item.is_string()) s.replacements.push_back(wide(item.as_string()));
    s.repl_index = num("repl_index", -1);
    s.symbol_page = num("symbol_tab", num("symbol_page", -1));  // (symbol_tab: the page past the built-in three, #127)
    if (auto* f = r.get("fill"); f && f->is_object()) {
        s.fill_open = true;
        if (auto* t = f->get("typed"); t && t->is_string()) s.fill_typed = wide(t->as_string());
        if (auto* items = f->get("items"); items && items->is_array())
            for (auto& row : items->items())
                if (row.is_array() && row.items().size() == 2 && row.items()[0].is_string() && row.items()[1].is_string())
                    s.fill_items.emplace_back(wide(row.items()[0].as_string()), wide(row.items()[1].as_string()));
        if (auto* i = f->get("index"); i && i->is_number()) s.fill_index = static_cast<int>(i->as_number());
    }
    s.symbol_cursor = num("symbol_cursor", 0);
    for (auto [key, list] : {std::pair{"symbol_names", &s.symbol_names}, std::pair{"symbol_keys", &s.symbol_keys}})
        if (auto* v = r.get(key); v && v->is_array())
            for (auto& item : v->items()) list->push_back(item.is_string() ? wide(item.as_string()) : std::wstring());
    auto* u = r.get("can_undo");
    s.can_undo = u && u->is_bool() && u->as_bool();
    auto* off = r.get("ja_off");  // 日文 (#36)
    s.ja_off = off && off->is_bool() && off->as_bool();
    if (std::string lock = str("kana_lock"); !lock.empty()) s.kana_lock = lock;
    state_ = std::move(s);
    if (auto* c = r.get("cfg"); c && c->is_object()) {
        auto flag = [&](const char* k, bool def) {
            auto* v = c->get(k);
            return v && v->is_bool() ? v->as_bool() : def;
        };
        auto text = [&](const char* k, const char* def) {
            auto* v = c->get(k);
            return v && v->is_string() ? v->as_string() : std::string(def);
        };
        auto number = [&](const char* k, int def) {
            auto* v = c->get(k);
            return v && v->is_number() ? static_cast<int>(v->as_number()) : def;
        };
        cfg_.shift_toggle = flag("shift_toggle", true);
        cfg_.start_mode = text("start_mode", "mixed");
        cfg_.lookup = flag("lookup", true);
        cfg_.space = text("space", "half");
        cfg_.full_width = flag("full_width", false);
        cfg_.ctrl_punct = flag("ctrl_full_punct", true);
        cfg_.cand_font = wide(text("cand_font", "Microsoft JhengHei UI"));
        cfg_.cand_font_size = number("cand_font_size", 18);
        cfg_.game_keys = flag("game_keys", true);
        cfg_.simplified = flag("simplified", false);
        cfg_.simplified_hotkey = flag("simplified_hotkey", false);
        if (!parse_hotkey(text("simplified_key", "Ctrl+F1"), cfg_.script_vk, cfg_.script_ctrl, cfg_.script_alt,
                          cfg_.script_shift))
            cfg_.script_vk = 0;  // (not a key: no key at all)
        cfg_.symbols_stay_open = flag("symbols_stay_open", false);
        // 日文 (#36): on, and its keys (a key that does not parse: none)
        cfg_.ja_enabled = flag("ja_enabled", false);
        cfg_.ja_fkeys = flag("ja_fkeys", true);
        for (auto [key, def, hk] : {std::tuple{"ja_switch_key", "Ctrl+F2", &cfg_.ja_switch},
                                    std::tuple{"ja_hira_key", "Ctrl+F6", &cfg_.ja_hira},
                                    std::tuple{"ja_kata_key", "Ctrl+F7", &cfg_.ja_kata},
                                    std::tuple{"ja_auto_key", "Ctrl+F8", &cfg_.ja_auto}})
            if (!parse_hotkey(text(key, def), hk->vk, hk->ctrl, hk->alt, hk->shift)) hk->vk = 0;
        set_appearance_from(c->get("appearance"), wide(text("appearance_dir", "")));
    }
}

bool TextService::call(ITfContext* ctx, Json request) {
    // 中日混打 (#36): every request to the Chinese composer (and a kana lock) says whether that mode is on - the engine
    // reads the letters as romaji then; a new engine (restarted) learns it from the next key too
    if (!request.get("ja")) request["ja_mixed"] = Json(japanese_ && ja_mixed_);
    Json reply;
    if (!ask(request, reply)) {
        // the engine is gone: leave what is on screen and let keys through
        if (composition_ && comp_context_) {
            ComPtr<ITfContext> c = comp_context_;
            ComPtr<ITfComposition> comp = composition_;  // (not the member: reset below, see leave_field)
            edit(c.Get(), [comp](TfEditCookie ec) { comp->EndComposition(ec); });
        }
        composition_.Reset();
        comp_context_.Reset();
        state_ = State{};
        hide_ui();
        return false;
    }
    read_reply(reply);
    if (state_.ja_off && japanese_ && ja_mixed_ && !request.get("ja")) {
        // (中日混打 not possible - no Japanese data: the key was typed as Chinese's; the mode follows - findings #171)
        japanese_ = false;
        update_mode_ui();
        show_mode(english_ ? L"英" : L"中");
    }
    auto* commit = reply.get("commit");
    sync(ctx, commit && commit->is_string() ? wide(commit->as_string()) : std::wstring());
    auto* handled = reply.get("handled");
    return !handled || !handled->is_bool() || handled->as_bool();
}

void TextService::sync(ITfContext* ctx, const std::wstring& commit) {
    if (!ctx) return;
    ComPtr<ITfContext> c(ctx);
    edit(ctx, [this, c, commit](TfEditCookie ec) {
        set_text(ec, c.Get(), commit);
        place_ui(ec, c.Get());
    });
}

void TextService::check_context(ITfContext* ctx) {
    // 接續前文選字 (#37): the engine reads what it just sent before the next sentence; at each sentence's first key,
    // while it may hold that text, the text right before the caret must still be it (in the same field), line breaks
    // after it allowed (Enter pressed in a document: the next line goes on from it, the user's call 2026-11-15) - the
    // caret moved, text pasted or changed, a message sent (the box emptied), a sentence started and dropped and the
    // caret moved after: the engine is told to drop it. Nothing typed is logged.
    if (!engine_context_) return;
    auto same = std::make_shared<int>(-1);  // -1: the session did not run now (then it counts as changed)
    if (sent_range_ && sent_context_.Get() == ctx && !sent_text_.empty()) {
        ComPtr<ITfContext> c(ctx);
        std::wstring want_text = sent_text_;
        edit(ctx, [c, want_text, same](TfEditCookie ec) {
            *same = 0;
            TF_SELECTION sel{};
            ULONG fetched = 0;
            if (FAILED(c->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &fetched)) || !fetched) return;
            ComPtr<ITfRange> caret;
            caret.Attach(sel.range);
            ComPtr<ITfRange> before;
            if (FAILED(caret->Clone(&before))) return;
            before->Collapse(ec, TF_ANCHOR_START);
            // line breaks allowed between the text sent and the caret (\r\n is two) - not after a lone mark sent (Ctrl+.
            // after a sentence): any paragraph ending in 。 would pass, the caret clicked anywhere (code-reviewer)
            // (a word character by code point, not by locale - the DLL runs in the host program's: Han, 注音, kana,
            // letters and digits plain or full-width; 。，？ are none of these)
            auto word_char = [](wchar_t ch) {
                return (ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
                       (ch >= 0x3041 && ch <= 0x30FF) || (ch >= 0x3105 && ch <= 0x312F) ||
                       (ch >= 0x3400 && ch <= 0x9FFF) || (ch >= 0xF900 && ch <= 0xFAFF) ||
                       (ch >= 0xD800 && ch <= 0xDFFF) ||  // (a character beyond the BMP: Han of the extensions)
                       (ch >= 0xFF10 && ch <= 0xFF19) || (ch >= 0xFF21 && ch <= 0xFF3A) || (ch >= 0xFF41 && ch <= 0xFF5A);
            };
            bool words = std::any_of(want_text.begin(), want_text.end(), word_char);
            const LONG BREAKS = words ? 8 : 0;
            LONG want = static_cast<LONG>(want_text.size()) + BREAKS, moved = 0;
            before->ShiftStart(ec, -want, &moved, nullptr);
            std::wstring buf(static_cast<size_t>(want) + 1, L'\0');
            ULONG got = 0;
            before->GetText(ec, 0, buf.data(), static_cast<ULONG>(buf.size()), &got);
            std::wstring text(buf.data(), got);
            // (\r \n, Word's \v for Shift+Enter, the Unicode line and paragraph separators)
            size_t end = text.find_last_not_of(L"\r\n\v  ");
            text = end == std::wstring::npos ? std::wstring() : text.substr(0, end + 1);
            *same = text.size() >= want_text.size() &&
                    text.compare(text.size() - want_text.size(), want_text.size(), want_text) == 0 ? 1 : 0;
        }, false);
    }
    if (*same == 1) return;
    debug("context lost");
    engine_context_ = false;
    Json req = Json::object();
    req["op"] = Json("context_lost");
    Json reply;
    if (ask(req, reply)) read_reply(reply);  // (a changed config.json rides on the first reply: code-reviewer)
}

bool TextService::undo(ITfContext* ctx) {
    // 拿回重選: the text just sent becomes the composition again, right where it is
    auto done = std::make_shared<bool>(false);
    ComPtr<ITfContext> c(ctx);
    HRESULT hr = edit(ctx, [this, c, done](TfEditCookie ec) {
        if (!sent_range_ || sent_context_.Get() != c.Get()) {
            debug("undo: no range or other context");
            return;
        }
        // still there, right before the caret?
        TF_SELECTION sel{};
        ULONG fetched = 0;
        if (FAILED(c->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &fetched)) || !fetched) return;
        ComPtr<ITfRange> caret;
        caret.Attach(sel.range);
        // the text just before the caret must still be what was sent (ranges kept from
        // then may have collapsed: some apps rebuild their text)
        ComPtr<ITfRange> sent;
        if (FAILED(caret->Clone(&sent))) return;
        sent->Collapse(ec, TF_ANCHOR_START);
        LONG want = static_cast<LONG>(sent_text_.size()), moved = 0;
        sent->ShiftStart(ec, -want, &moved, nullptr);
        std::wstring buf(sent_text_.size() + 1, L'\0');
        ULONG got = 0;
        sent->GetText(ec, 0, buf.data(), static_cast<ULONG>(buf.size()), &got);
        if (moved != -want || std::wstring(buf.data(), got) != sent_text_) {
            ComPtr<ITfRange> all;
            LONG back = 0;
            std::wstring doc(200, L' ');
            ULONG n = 0;
            if (SUCCEEDED(c->GetStart(ec, &all)) && all) {
                ComPtr<ITfRange> end;
                c->GetEnd(ec, &end);
                if (end) all->ShiftEndToRange(ec, end.Get(), TF_ANCHOR_END);
                all->GetText(ec, 0, doc.data(), 200, &n);
                LONG cmp = 9;
                caret->CompareStart(ec, all.Get(), TF_ANCHOR_START, &cmp);
                back = cmp;
            }
            // (lengths only: the log never holds what was typed)
            debug("undo: text differs: " + std::to_string(got) + " vs " + std::to_string(sent_text_.size()) +
                  " characters, moved=" + std::to_string(moved) + " back=" + std::to_string(back) + " before=" +
                  std::to_string(n));
            return;
        }
        Json req = Json::object();
        req["op"] = Json("undo");
        Json reply;
        if (!ask(req, reply)) return;
        read_reply(reply);
        if (state_.composition.empty()) return;
        if (composition_) end_composition(ec);
        if (!start_composition(ec, c.Get(), sent.Get())) return;
        sent_range_.Reset();
        sent_context_.Reset();
        set_text(ec, c.Get(), L"");
        place_ui(ec, c.Get());
        *done = true;
    });
    (void)hr;
    if (!*done) {
        state_.can_undo = false;
        sent_range_.Reset();
    }
    return *done;
}

bool TextService::undo_by_keys() {
    // The app shows TSF only the text being typed (older apps, through the IMM32
    // layer): the engine takes the text back, Backspaces delete it from the app,
    // and the composition comes back once the mark key arrives after them.
    Json req = Json::object();
    req["op"] = Json("undo");
    Json reply;
    if (!ask(req, reply)) return false;
    auto* d = reply.get("deleted");
    std::string deleted = d && d->is_string() ? d->as_string() : std::string();
    read_reply(reply);
    if (deleted.empty()) return false;
    std::vector<INPUT> in;
    size_t count = from_utf8(deleted).size();
    for (size_t k = 0; k <= count; ++k) {
        WORD vk = k < count ? VK_BACK : UNDO_MARK;
        for (DWORD flags : {0UL, static_cast<DWORD>(KEYEVENTF_KEYUP)}) {
            INPUT i{};
            i.type = INPUT_KEYBOARD;
            i.ki.wVk = vk;
            i.ki.dwFlags = flags;
            in.push_back(i);
        }
    }
    undoing_ = SendInput(static_cast<UINT>(in.size()), in.data(), sizeof(INPUT)) == in.size();
    if (!undoing_) reset_engine();  // nothing was deleted: drop the attempt
    sent_range_.Reset();
    return true;
}

// ---- inside edit sessions -----------------------------------------------------------------

HRESULT TextService::edit(ITfContext* ctx, std::function<void(TfEditCookie)> fn, bool write) {
    if (!ctx) return E_INVALIDARG;
    auto* session = new EditSession(std::move(fn));
    HRESULT hr_session = E_FAIL;
    DWORD rw = write ? TF_ES_READWRITE : TF_ES_READ;
    HRESULT hr = ctx->RequestEditSession(client_id_, session, rw | TF_ES_SYNC, &hr_session);
    if (FAILED(hr) || hr_session == TF_E_SYNCHRONOUS)  // not allowed right now: as soon as it is
        hr = ctx->RequestEditSession(client_id_, session, rw | TF_ES_ASYNCDONTCARE, &hr_session);
    session->Release();
    return FAILED(hr) ? hr : hr_session;
}

bool TextService::start_composition(TfEditCookie ec, ITfContext* ctx, ITfRange* where) {
    ComPtr<ITfRange> range;
    if (where) {
        where->Clone(&range);
    } else {
        ComPtr<ITfInsertAtSelection> ins;
        if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ins)))) return false;
        if (FAILED(ins->InsertTextAtSelection(ec, TF_IAS_QUERYONLY, nullptr, 0, &range)) || !range) return false;
    }
    ComPtr<ITfContextComposition> cc;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&cc)))) return false;
    ComPtr<ITfComposition> comp;
    if (FAILED(cc->StartComposition(ec, range.Get(), static_cast<ITfCompositionSink*>(this), &comp)) || !comp)
        return false;
    composition_ = comp;
    comp_context_ = ctx;
    last_end_ok_ = last_tip_ok_ = last_comp_ok_ = false;
    watch_layout(ctx);
    ask_position(ctx);
    return true;
}

void TextService::watch_layout(ITfContext* ctx) {
    if (layout_context_.Get() == ctx) return;
    if (layout_context_ && layout_cookie_ != TF_INVALID_COOKIE) {
        ComPtr<ITfSource> source;
        if (SUCCEEDED(layout_context_->QueryInterface(IID_PPV_ARGS(&source)))) source->UnadviseSink(layout_cookie_);
    }
    layout_context_.Reset();
    layout_cookie_ = TF_INVALID_COOKIE;
    if (!ctx) return;
    ComPtr<ITfSource> source;
    if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&source))) &&
        SUCCEEDED(source->AdviseSink(IID_ITfTextLayoutSink, static_cast<ITfTextLayoutSink*>(this), &layout_cookie_)))
        layout_context_ = ctx;
    else
        layout_cookie_ = TF_INVALID_COOKIE;
}

STDMETHODIMP TextService::OnLayoutChange(ITfContext* ctx, TfLayoutCode code, ITfContextView*) {
    // the text being typed was drawn (or moved): put the boxes where it is now
    try {
        if (code == TF_LC_DESTROY) {
            watch_layout(nullptr);
        } else if (composition_ && ctx && comp_context_.Get() == ctx && !away_doc_) {  // (away: the boxes stay hidden)
            ComPtr<ITfContext> c = ctx;
            edit(c.Get(), [this, c](TfEditCookie ec) {
                if (composition_) place_ui(ec, c.Get());
            }, false);
        }
    } catch (...) {
    }
    return S_OK;
}

void TextService::end_composition(TfEditCookie ec) {
    if (!composition_) return;
    ComPtr<ITfRange> r;
    if (SUCCEEDED(composition_->GetRange(&r)) && r) {
        if (comp_context_) set_attribute(ec, comp_context_.Get(), r.Get(), false);
        r->SetText(ec, 0, L"", 0);
    }
    composition_->EndComposition(ec);
    composition_.Reset();
    comp_context_.Reset();
}

void TextService::set_attribute(TfEditCookie ec, ITfContext* ctx, ITfRange* range, bool on) {
    ComPtr<ITfProperty> prop;
    if (FAILED(ctx->GetProperty(GUID_PROP_ATTRIBUTE, &prop))) return;
    if (on && attr_atom_ != TF_INVALID_GUIDATOM) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_I4;
        v.lVal = static_cast<LONG>(attr_atom_);
        prop->SetValue(ec, range, &v);
    } else {
        prop->Clear(ec, range);
    }
}

void TextService::set_caret(TfEditCookie ec, ITfContext* ctx, ITfRange* range, LONG offset) {
    ComPtr<ITfRange> r;
    if (FAILED(range->Clone(&r))) return;
    r->Collapse(ec, TF_ANCHOR_START);
    LONG moved = 0;
    if (offset > 0) r->ShiftEnd(ec, offset, &moved, nullptr);
    r->Collapse(ec, TF_ANCHOR_END);
    TF_SELECTION sel{};
    sel.range = r.Get();
    sel.style.ase = TF_AE_NONE;
    sel.style.fInterimChar = FALSE;
    ctx->SetSelection(ec, 1, &sel);
}

void TextService::set_text(TfEditCookie ec, ITfContext* ctx, const std::wstring& commit) {
    if (comp_context_ && comp_context_.Get() != ctx) {  // (left behind in another field)
        composition_.Reset();
        comp_context_.Reset();
    }
    if (!commit.empty()) {
        engine_context_ = true;  // (接續前文選字, #37: checked at each sentence's first key from now on)
        ComPtr<ITfRange> r;
        LONG len = static_cast<LONG>(commit.size());
        if (composition_) {
            composition_->GetRange(&r);
            if (r) {
                r->SetText(ec, 0, commit.c_str(), len);
                set_attribute(ec, ctx, r.Get(), false);
                set_caret(ec, ctx, r.Get(), len);
            }
            composition_->EndComposition(ec);
            composition_.Reset();
            comp_context_.Reset();
        } else {
            ComPtr<ITfInsertAtSelection> ins;
            if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ins))) &&
                SUCCEEDED(ins->InsertTextAtSelection(ec, 0, commit.c_str(), len, &r)) && r)
                set_caret(ec, ctx, r.Get(), len);
        }
        if (r) {  // remembered for 拿回重選
            sent_range_ = r;
            sent_context_ = ctx;
            sent_text_ = commit;
            sent_at_ = GetTickCount64();
        }
    }
    if (!state_.composition.empty()) {
        if (!composition_ && !start_composition(ec, ctx)) return;
        ComPtr<ITfRange> r;
        if (FAILED(composition_->GetRange(&r)) || !r) return;
        r->SetText(ec, TF_ST_CORRECTION, state_.composition.c_str(), static_cast<LONG>(state_.composition.size()));
        set_attribute(ec, ctx, r.Get(), true);
        set_caret(ec, ctx, r.Get(), state_.cursor);
    } else if (composition_) {
        end_composition(ec);
    }
}

bool TextService::text_rect(TfEditCookie ec, ITfContext* ctx, ITfRange* range, RECT& rc) {
    ComPtr<ITfContextView> view;
    if (FAILED(ctx->GetActiveView(&view)) || !view) return false;
    BOOL clipped = FALSE;
    rc = RECT{};
    if (FAILED(view->GetTextExt(ec, range, &rc, &clipped))) return false;
    return rc.bottom > rc.top;
}

bool TextService::selection_rect(TfEditCookie ec, ITfContext* ctx, RECT& rc) {
    // the selection (the caret) as the app reports it through TSF: Chromium (Chrome, Edge) draws its own caret and has
    // no system caret, so caret_rect finds nothing there (#45)
    TF_SELECTION sel{};
    ULONG fetched = 0;
    if (FAILED(ctx->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &fetched)) || !fetched || !sel.range) return false;
    ComPtr<ITfRange> r;
    r.Attach(sel.range);
    return text_rect(ec, ctx, r.Get(), rc);
}

namespace {
// Java (AWT / Swing) draws its own caret and tells TSF nothing about where the text is; it says
// so through IMM32 only when told a candidate list opens (as Windows tells it for the Microsoft
// IME), and from then on, as the text changes (measured 2026-11-07, Live2D Cubism 5.3, Java 17).
bool java_window(HWND hwnd) {
    wchar_t cls[64] = L"";
    return hwnd && GetClassNameW(hwnd, cls, 64) && wcsncmp(cls, L"SunAwt", 6) == 0;
}

// Where an older app (through the IMM32 layer) said its candidate list or text goes, on screen
bool imm_rect(RECT& rc) {
    HWND hwnd = GetFocus();
    if (!hwnd) return false;
    HIMC himc = ImmGetContext(hwnd);
    if (!himc) return false;
    CANDIDATEFORM cand{};
    COMPOSITIONFORM comp{};
    int line = MulDiv(20, std::max<UINT>(GetDpiForWindow(hwnd), 96), 96);  // (no line height is told)
    bool found = true;
    if (ImmGetCandidateWindow(himc, 0, &cand) && cand.dwStyle != CFS_DEFAULT) {
        if (cand.dwStyle == CFS_EXCLUDE && cand.rcArea.bottom > cand.rcArea.top) {
            rc = cand.rcArea;  // the text, to keep clear of
        } else {               // the list's top left: right under the text
            rc = RECT{cand.ptCurrentPos.x, cand.ptCurrentPos.y - line, cand.ptCurrentPos.x + 1, cand.ptCurrentPos.y};
        }
    } else if (ImmGetCompositionWindow(himc, &comp) && comp.dwStyle != CFS_DEFAULT) {
        // where the text starts: its top left
        rc = RECT{comp.ptCurrentPos.x, comp.ptCurrentPos.y, comp.ptCurrentPos.x + 1, comp.ptCurrentPos.y + line};
    } else {
        found = false;
    }
    ImmReleaseContext(hwnd, himc);
    if (found) MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&rc), 2);
    return found;
}
}  // namespace

void TextService::ask_position(ITfContext* ctx) {
    // older apps that tell where the text is only when a candidate list opens (Java): told so
    // once, as the text starts
    TF_STATUS st{};
    if (!ctx || FAILED(ctx->GetStatus(&st)) || !(st.dwStaticFlags & TF_SS_TRANSITORY)) return;
    HWND hwnd = GetFocus();
    // (a Java frame may keep the focus on a child of another class that passes IME messages on
    // to the component: its top window says it is Java. Java answers on its own threads:
    // measured 23-136 us here, once per text)
    if (hwnd && (java_window(hwnd) || java_window(GetAncestor(hwnd, GA_ROOT))))
        SendMessageW(hwnd, WM_IME_NOTIFY, IMN_OPENCANDIDATE, 1);
}

static bool system_caret_rect(RECT& rc) {
    // the system caret of this thread, on screen (an app drawing its own caret has none: Chromium)
    GUITHREADINFO gti{sizeof gti};
    if (!GetGUIThreadInfo(GetCurrentThreadId(), &gti) || !gti.hwndCaret) return false;
    rc = gti.rcCaret;
    MapWindowPoints(gti.hwndCaret, nullptr, reinterpret_cast<POINT*>(&rc), 2);
    return rc.bottom > rc.top;
}

bool TextService::caret_rect(ITfContext*, RECT& rc) {
    // apps that tell TSF nothing: the system caret, else where it said through IMM32, else the
    // bottom of the window
    if (system_caret_rect(rc)) return true;
    if (imm_rect(rc)) return true;  // (0-5 us here)
    HWND fg = GetForegroundWindow();
    if (fg && GetWindowRect(fg, &rc)) {
        rc.left += 40;
        rc.top = rc.bottom - 80;
        rc.bottom -= 60;
        rc.right = rc.left + 1;
        return true;
    }
    return false;
}

namespace {
// terminals draw the text being typed themselves and tell TSF only the cell it starts at
const wchar_t* const TERMINAL_CLASSES[] = {L"ConsoleWindowClass", L"CASCADIA_HOSTING_WINDOW_CLASS", L"mintty",
                                           L"VirtualConsoleClass", L"PuTTY", L"Alacritty", L"org.wezfurlong.wezterm"};

bool wide_char(wchar_t c) {  // two terminal cells: Chinese, zhuyin, full-width forms
    return (c >= 0x1100 && c <= 0x115F) || (c >= 0x2E80 && c <= 0xA4CF) || (c >= 0xAC00 && c <= 0xD7A3) ||
           (c >= 0xD800 && c <= 0xDBFF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE4F) ||
           (c >= 0xFF00 && c <= 0xFF60) || (c >= 0xFFE0 && c <= 0xFFE6);
}

int cells(const std::wstring& text, int upto) {  // terminal cells taken by text[0, upto)
    int n = 0;
    for (int i = 0; i < upto && i < static_cast<int>(text.size()); ++i) {
        if (text[i] >= 0xDC00 && text[i] <= 0xDFFF) continue;  // (the second half of a pair)
        n += wide_char(text[i]) ? 2 : 1;
    }
    return n;
}

bool in_app_container() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD is = 0, n = 0;
    bool yes = GetTokenInformation(token, TokenIsAppContainer, &is, sizeof is, &n) && is;
    CloseHandle(token);
    return yes;
}

// The Windows 11 search box and Start (immersive apps) are in a layer above every topmost
// window: the IME's windows are seen there owned by the app's window (Popup::set_owner; measured
// 2026-11-06: layer 15 unowned, hidden; 6 owned, as the search box). Elsewhere they belong to no
// window, as always. Only a window of this thread (another's would tie the two input queues).
void own_popups(ITfContext* ctx) {
    // (the search box is an app container too, should IsImmersiveProcess not say it)
    static const bool immersive = IsImmersiveProcess(GetCurrentProcess()) != FALSE || in_app_container();
    if (!immersive) return;
    ComPtr<ITfContextView> view;
    HWND hwnd = nullptr;
    if (SUCCEEDED(ctx->GetActiveView(&view)) && view) view->GetWnd(&hwnd);
    if (!hwnd) hwnd = GetFocus();  // (when the app tells no window)
    if (!hwnd) hwnd = GetForegroundWindow();
    HWND root = hwnd ? GetAncestor(hwnd, GA_ROOT) : nullptr;
    bool mine = root && GetWindowThreadProcessId(root, nullptr) == GetCurrentThreadId();
    Popup::set_owner(mine ? root : nullptr);
}
}  // namespace

bool TextService::in_terminal(ITfContext* ctx) {
    ComPtr<ITfContextView> view;
    HWND hwnd = nullptr;
    if (SUCCEEDED(ctx->GetActiveView(&view)) && view) view->GetWnd(&hwnd);
    if (!hwnd) hwnd = GetForegroundWindow();
    HWND root = hwnd ? GetAncestor(hwnd, GA_ROOT) : nullptr;
    wchar_t cls[256] = L"";
    if (!root || !GetClassNameW(root, cls, 256)) return false;
    for (auto* t : TERMINAL_CLASSES)
        if (wcscmp(cls, t) == 0) return true;
    return false;
}

bool TextService::char_rect(TfEditCookie ec, ITfContext* ctx, int at, RECT& rc) {
    // character `at` of the text being typed, as the app reports it
    if (!composition_) return false;
    ComPtr<ITfRange> r, ch;
    if (FAILED(composition_->GetRange(&r)) || !r || FAILED(r->Clone(&ch))) return false;
    ch->Collapse(ec, TF_ANCHOR_START);
    LONG moved = 0;
    if (at) {
        ch->ShiftStart(ec, at, &moved, nullptr);
        if (moved != at) return false;
        ch->Collapse(ec, TF_ANCHOR_START);
    }
    ch->ShiftEnd(ec, 1, &moved, nullptr);
    // (older apps, through the IMM32 layer, report the line from there: no character is that wide)
    return moved && text_rect(ec, ctx, ch.Get(), rc) && rc.right - rc.left <= 2 * (rc.bottom - rc.top);
}

void TextService::place_ui(TfEditCookie ec, ITfContext* ctx) {
    own_popups(ctx);
    RECT comp_rc{}, end_rc{};
    bool have_comp = false, have_end = false;
    if (composition_) {
        ComPtr<ITfRange> r;
        if (SUCCEEDED(composition_->GetRange(&r)) && r) {
            have_comp = text_rect(ec, ctx, r.Get(), comp_rc);
            // the last character: the hint goes right after it
            ComPtr<ITfRange> last;
            if (SUCCEEDED(r->Clone(&last))) {
                last->Collapse(ec, TF_ANCHOR_END);
                LONG moved = 0;
                last->ShiftStart(ec, -1, &moved, nullptr);
                have_end = moved != 0 && text_rect(ec, ctx, last.Get(), end_rc);
            }
        }
    }
    // (#102, GitHub Issue #13: an app that told where the text is and just cannot now - Discord on a second screen, still
    // laying it out - the candidate box stays where it was last put right in this text, as the hint does (last_end_rc_),
    // not at the guesses below, which put it at the window's left edge for a moment; one that never told: as before)
    if (have_comp) {
        last_comp_rc_ = comp_rc;
        last_comp_ok_ = true;
    } else if (composition_ && last_comp_ok_) {
        RECT caret{};  // (a system caret still goes first, as before: it follows a scroll or a moved window - findings #275)
        if (!system_caret_rect(caret)) {
            comp_rc = last_comp_rc_;
            have_comp = true;
        }
    }
    // nothing being typed (快速填入 opened, the symbol keyboard): the system caret as before (Notepad), else where the app
    // says the caret is through TSF (#45: Chrome and Edge have no system caret, and the box went to the window's bottom
    // left), else IMM32 and the window's bottom (caret_rect). While typing with no place for the text: as before #45
    // (caret_rect, the system caret first)
    if (!have_comp && !system_caret_rect(comp_rc) && (composition_ || !selection_rect(ec, ctx, comp_rc)) &&
        !caret_rect(ctx, comp_rc))
        comp_rc = RECT{100, 100, 101, 120};
    if (!have_end) end_rc = comp_rc;
    // Older apps (through the IMM32 layer) report from the caret to the end of the line,
    // not the character: no character is that wide, so the caret is its left edge.
    bool line_rect = end_rc.right - end_rc.left > 2 * (end_rc.bottom - end_rc.top);
    if (line_rect) end_rc.right = end_rc.left;

    // Where character `at` of the text is. A terminal tells only the cell the text starts at
    // (whatever is asked), so it is worked out from there: Chinese and zhuyin take two cells.
    // Other apps may not know yet, the text just changed (Discord, browsers): then a box
    // stays where it was last put right, not back at the start of the text; the app says when
    // it knows (OnLayoutChange) and everything is put in place again.
    int len = static_cast<int>(state_.composition.size());
    bool terminal = composition_ && len && in_terminal(ctx);
    RECT cell{};
    bool have_cell = false;
    if (terminal) {
        ComPtr<ITfRange> r;
        have_cell = SUCCEEDED(composition_->GetRange(&r)) && r && text_rect(ec, ctx, r.Get(), cell);
    }
    auto rect_of = [&](int at, RECT& out) {
        if (at < 0 || at >= len) return false;
        if (!terminal) return char_rect(ec, ctx, at, out);
        if (!have_cell) return false;
        int h = cell.bottom - cell.top, cw = cell.right - cell.left;
        if (cw < h / 4 || cw > h) cw = std::max(1, h / 2);  // (one cell: about half as wide as high)
        out = cell;
        out.left = cell.left + cells(state_.composition, at) * cw;
        out.right = out.left + (wide_char(state_.composition[at]) ? 2 : 1) * cw;
        return true;
    };
    if (!len) last_end_ok_ = last_tip_ok_ = last_comp_ok_ = false;
    RECT rc{};
    bool exact_end = len && rect_of(len - 1, rc);
    if (exact_end) {
        end_rc = rc;
        last_end_rc_ = rc;
        last_end_ok_ = true;
        line_rect = false;
    } else if (last_end_ok_) {
        end_rc = last_end_rc_;
        exact_end = true;
    }
    debug("place_ui: comp=" + std::to_string(len) + " chars, hint=" + std::to_string(state_.hint.size()) +
          " chars, terminal=" + std::to_string(terminal) + " have_comp=" + std::to_string(have_comp) +
          " have_end=" + std::to_string(have_end) + " exact_end=" + std::to_string(exact_end) + " end=" +
          std::to_string(end_rc.left) + "," + std::to_string(end_rc.top) + "," + std::to_string(end_rc.right) + "," +
          std::to_string(end_rc.bottom));
    // the 中／英 box is under the line for a moment: gone as soon as another box comes up there - the 訊息提示 too
    if (!state_.candidates.empty() || !state_.zhuyin_tip.empty() || state_.symbol_page >= 0) {
        if (mode_win_) mode_win_->hide();
        if (notice_win_) notice_win_->hide();
    }
    if (!state_.candidates.empty()) {
        if (!cand_win_) {
            cand_win_ = std::make_unique<CandidateWindow>();
            cand_win_->on_pick = [this](int i) { pick_candidate(i); };
            cand_win_->on_pick_at = [this](int i) { pick_candidate_at(i); };
            cand_win_->on_expand = [this] { candidates_op("expand"); };
            cand_win_->on_fold = [this] { candidates_op("fold"); };
        }
        if (state_.cand_expanded)
            cand_win_->show_grid(state_.cand_grid, state_.cand_grid_index, state_.cand_first, state_.cand_pages,
                                 cfg_.cand_font, cfg_.cand_font_size, state_.cand_labels, comp_rc);
        else
            cand_win_->show(state_.candidates, state_.cand_index, state_.cand_page, state_.cand_pages,
                            cfg_.cand_font, cfg_.cand_font_size, state_.cand_labels, state_.cand_per_line, comp_rc);
    } else if (cand_win_) {
        cand_win_->hide();
    }
    // only while it is open - after ↑ (repl_index >= 0): never by itself when the caret comes before a character,
    // after a pick or after Esc closed another box (#68, the user 2026-11-24)
    if (!state_.replacements.empty() && state_.repl_index >= 0 && state_.candidates.empty() && state_.symbol_page < 0) {
        // above the character after the caret
        RECT at_rc = comp_rc;
        if (rect_of(state_.cursor, rc)) at_rc = rc;
        if (!bar_win_) {
            bar_win_ = std::make_unique<ReplacementBar>();
            bar_win_->on_pick = [this](int i) { pick_replacement(i); };
        }
        bar_win_->show(state_.replacements, state_.repl_index, at_rc);
    } else if (bar_win_) {
        bar_win_->hide();
    }
    if (!state_.hint.empty() && state_.candidates.empty() && state_.symbol_page < 0) {
        if (!hint_win_) hint_win_ = std::make_unique<HintWindow>();
        // (after the last character; with the caret inside - a bracket Tab closes there, #97 findings #260 - after the
        // character before the caret, where Tab puts it)
        RECT hint_rc = end_rc;
        bool rough = line_rect || !exact_end;
        if (state_.cursor > 0 && state_.cursor < len && rect_of(state_.cursor - 1, rc)) {
            hint_rc = rc;
            rough = false;
        }
        hint_win_->show(state_.hint, hint_rc, 0, rough);
    } else if (hint_win_) {
        hint_win_->hide();
    }
    if (!state_.zhuyin_tip.empty() && state_.candidates.empty() && state_.replacements.empty() &&
        state_.symbol_page < 0) {
        // under the keys of the unfinished syllable (their first character), like the ASUS IME
        RECT at_rc = end_rc;  // (an app that tells only the caret: under that)
        if (rect_of(state_.zhuyin_tip_at, rc)) {
            at_rc = rc;
            last_tip_rc_ = rc;
            last_tip_ok_ = true;
        } else if (last_tip_ok_) {
            at_rc = last_tip_rc_;
        }
        if (!tip_win_) tip_win_ = std::make_unique<ZhuyinTip>();
        tip_win_->show(state_.zhuyin_tip, at_rc);
    } else if (tip_win_) {
        tip_win_->hide();
    }
    if (state_.symbol_page >= 0) {
        if (!keyboard_) {
            keyboard_ = std::make_unique<SymbolKeyboard>();
            keyboard_->on_key = [this](char k) { symbol_key(k); };
            keyboard_->on_page = [this](int p) { symbol_page(p); };
            keyboard_->on_close = [this] { close_symbols(); };
        }
        keyboard_->show(state_.symbol_page, state_.symbol_cursor, state_.symbol_names, state_.symbol_keys, comp_rc);
    } else if (keyboard_) {
        keyboard_->hide();
    }
    if (state_.fill_open) {  // 快速填入 (#21): where the candidates would be
        if (!fill_win_) {
            fill_win_ = std::make_unique<FillWindow>();
            fill_win_->on_pick = [this](int i) { pick_fill(i); };
        }
        fill_win_->show(state_.fill_typed, state_.fill_items, state_.fill_index, cfg_.cand_font, cfg_.cand_font_size,
                        comp_rc);
    } else if (fill_win_) {
        fill_win_->hide();
    }
}

void TextService::hide_ui() {
    if (cand_win_) cand_win_->hide();
    if (bar_win_) bar_win_->hide();
    if (hint_win_) hint_win_->hide();
    if (tip_win_) tip_win_->hide();
    if (keyboard_) keyboard_->hide();
    if (fill_win_) fill_win_->hide();
}

// ---- mouse and menu -----------------------------------------------------------------------

namespace {
// the context with the focus, for edits not started by a key
ComPtr<ITfContext> focused_context(ITfThreadMgr* tm) {
    ComPtr<ITfDocumentMgr> doc;
    ComPtr<ITfContext> ctx;
    if (tm && SUCCEEDED(tm->GetFocus(&doc)) && doc) doc->GetTop(&ctx);
    return ctx;
}
}  // namespace

void TextService::pick_candidate(int index) {
    ComPtr<ITfContext> ctx = comp_context_ ? comp_context_ : focused_context(thread_mgr_.Get());
    // (the key of that place on the page: the list's keys may be letters, ten of them - #23)
    if (!ctx || index < 0 || index >= static_cast<int>(state_.cand_labels.size())) return;
    Json req = Json::object();
    req["op"] = Json("key");
    req["ch"] = Json(narrow(std::wstring(1, state_.cand_labels[index])));
    if (pure_ja()) req["ja"] = Json(true);  // (日文 #36: the Japanese composer's list)
    call(ctx.Get(), req);
}

void TextService::pick_fill(int index) {
    ComPtr<ITfContext> ctx = comp_context_ ? comp_context_ : focused_context(thread_mgr_.Get());
    if (!ctx || index < 0) return;
    Json req = Json::object();
    req["op"] = Json("pick_fill");
    req["index"] = Json(index);
    call(ctx.Get(), req);
}

void TextService::pick_candidate_at(int index) {
    ComPtr<ITfContext> ctx = comp_context_ ? comp_context_ : focused_context(thread_mgr_.Get());
    if (!ctx || index < 0) return;
    Json req = Json::object();
    req["op"] = Json("pick_at");
    req["index"] = Json(index);
    call(ctx.Get(), req);
}

void TextService::candidates_op(const char* op) {
    // expand: as → would (the list spreads out); fold: back to the list
    ComPtr<ITfContext> ctx = comp_context_ ? comp_context_ : focused_context(thread_mgr_.Get());
    if (!ctx) return;
    Json req = Json::object();
    if (std::string(op) == "expand") {
        req["op"] = Json("key");
        req["special"] = Json("RIGHT");
        if (pure_ja()) req["ja"] = Json(true);  // (日文 #36: its list does not spread out; → is the next one)
    } else {
        req["op"] = Json("fold");
    }
    call(ctx.Get(), req);
}

void TextService::pick_replacement(int index) {
    // clicked: ↑ into the bar, → to it, Enter
    ComPtr<ITfContext> ctx = comp_context_ ? comp_context_ : focused_context(thread_mgr_.Get());
    if (!ctx || index < 0) return;
    Json req = Json::object();
    req["op"] = Json("key");
    if (state_.repl_index < 0) {
        req["special"] = Json("UP");
        call(ctx.Get(), req);
    }
    for (int k = std::max(state_.repl_index, 0); k < index; ++k) {
        req["special"] = Json("RIGHT");
        call(ctx.Get(), req);
    }
    for (int k = state_.repl_index; k > index; --k) {
        req["special"] = Json("LEFT");
        call(ctx.Get(), req);
    }
    req["special"] = Json("ENTER");
    call(ctx.Get(), req);
}

void TextService::symbol_key(char key) {
    ComPtr<ITfContext> ctx = focused_context(thread_mgr_.Get());
    if (!ctx) return;
    Json req = Json::object();
    req["op"] = Json("key");
    req["ch"] = Json(std::string(1, key));
    call(ctx.Get(), req);
}

void TextService::symbol_page(int page) {
    ComPtr<ITfContext> ctx = focused_context(thread_mgr_.Get());
    if (!ctx) return;
    int pages = static_cast<int>(state_.symbol_names.size());  // (符號鍵盤自訂, #69: as many as are shown)
    if (pages <= 0) return;
    int steps = ((page - state_.symbol_page) % pages + pages) % pages;
    for (int k = 0; k < steps; ++k) {
        Json req = Json::object();
        req["op"] = Json("key");
        req["special"] = Json("PGDN");
        call(ctx.Get(), req);
    }
}

void TextService::close_symbols() {
    Json req = Json::object();
    req["op"] = Json("close_symbols");
    Json reply;
    if (ask(req, reply)) read_reply(reply);
    if (keyboard_) keyboard_->hide();
    if (fill_win_) fill_win_->hide();
}

void TextService::show_menu(POINT pt) {
    if (ComPtr<ITfContext> ctx = focused_context(thread_mgr_.Get())) own_popups(ctx.Get());
    if (!hint_win_) hint_win_ = std::make_unique<HintWindow>();
    HWND owner = hint_win_->hwnd();
    if (!owner) {  // (made on first use)
        RECT r{-100, -100, -99, -99};
        hint_win_->show(L" ", r);
        hint_win_->hide();
        owner = hint_win_->hwnd();
    }
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"兩儀輸入法設定 (&S)");
    // (no 切換到英文 / 中文: a left click on the button does it - the user 2026-11-25; with 日文輸入 on, Chinese <->
    // Japanese as Ctrl+F2 does, and on the Japanese side the kana choices, the one in use ticked - 日文 #36, the user)
    if (cfg_.ja_enabled) AppendMenuW(menu, MF_STRING, 2, japanese_ ? L"切換到中文 (&C)" : L"切換到日文 (&J)");
    static const struct {
        UINT id;
        const wchar_t* text;
        const char* lock;
    } kana[] = {{10, L"自動判斷 (&A)", "auto"}, {11, L"只打平假名 (&H)", "hira"}, {12, L"只打片假名 (&K)", "kata"}};
    if (japanese_) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        for (auto& k : kana)
            AppendMenuW(menu, MF_STRING | (state_.kana_lock == k.lock ? MF_CHECKED : 0), k.id, k.text);
    }
    int cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, owner, nullptr);
    DestroyMenu(menu);
    if (cmd == 1) {
        open_settings();
        return;
    }
    if (cmd == 2 && cfg_.ja_enabled) {
        ComPtr<ITfContext> ctx = comp_context_ ? comp_context_ : focused_context(thread_mgr_.Get());
        switch_side(ctx.Get());
        return;
    }
    for (auto& k : kana) {
        if (cmd != static_cast<int>(k.id) || !japanese_) continue;
        ComPtr<ITfContext> ctx = comp_context_ ? comp_context_ : focused_context(thread_mgr_.Get());
        Json req = Json::object();
        req["op"] = Json("ja_kana");
        req["lock"] = Json(std::string(k.lock));
        if (ctx) call(ctx.Get(), req);
        if (button_) button_->update();  // (ア while katakana is locked)
    }
}

// ---- Chinese / English --------------------------------------------------------------------

void TextService::show_mode(const std::wstring& text, bool notice) {
    // a moment's 中／英／全形 box at the caret
    RECT rc;
    ComPtr<ITfContext> ctx = focused_context(thread_mgr_.Get());
    bool found = false;
    if (ctx) {
        auto out = std::make_shared<RECT>();
        auto ok = std::make_shared<bool>(false);
        ComPtr<ITfContext> c = ctx;
        edit(ctx.Get(), [this, c, out, ok](TfEditCookie ec) {
            TF_SELECTION sel{};
            ULONG fetched = 0;
            if (SUCCEEDED(c->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &fetched)) && fetched) {
                ComPtr<ITfRange> r;
                r.Attach(sel.range);
                *ok = text_rect(ec, c.Get(), r.Get(), *out);
            }
        }, false);
        if (*ok) {
            rc = *out;
            found = true;
        }
    }
    if (!found && !caret_rect(ctx.Get(), rc)) return;
    if (ctx) own_popups(ctx.Get());  // (Shift before anything was typed in the search box)
    auto& win = notice ? notice_win_ : mode_win_;
    // (the two boxes sit at the same spot: the one coming up closes the other - a Shift tap over "Insert 沒有放開"
    // drew 英 on top of it, findings #135)
    if (auto& other = notice ? mode_win_ : notice_win_) other->hide();
    if (!win) {
        win = std::make_unique<HintWindow>();
        win->look = notice ? "notice" : "mode";  // (自訂外觀: each its own photo - 訊息提示 #73, wider than 中)
    }
    // under the line: right after the caret, what is typed next came out behind it (beside the caret as
    // before while the candidates, the zhuyin under the keys or the symbol keyboard are there already)
    bool below = state_.candidates.empty() && state_.zhuyin_tip.empty() && state_.symbol_page < 0;
    // (a message stays 2 s, long enough to read "Insert 沒有放開" - the user 2026-11-25; 中／英 0.8 s)
    win->show(text, rc, notice ? 2000 : 800, false, below);
}

void TextService::toggle_mode() {
    if (japanese_) {
        // 日文 (#36): the taskbar's button (or its menu) on the Japanese side goes back to Chinese, as Ctrl+F2 does -
        // never a silent flip of the Chinese side's 中／英 meanwhile (findings #158)
        ComPtr<ITfContext> ctx = comp_context_ ? comp_context_ : focused_context(thread_mgr_.Get());
        switch_side(ctx.Get());
        return;
    }
    if (state_.symbol_page >= 0 || state_.fill_open) close_symbols();
    english_ = !english_;
    update_mode_ui();
    show_mode(english_ ? L"英" : L"中");
}

void TextService::update_mode_ui() {
    DWORD conv = get_compartment(GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION);
    bool english = english_ && !japanese_;  // (日文 #36: the taskbar shows the native mode on the Japanese side)
    DWORD want = english ? (conv & ~static_cast<DWORD>(TF_CONVERSIONMODE_NATIVE)) : (conv | TF_CONVERSIONMODE_NATIVE);
    if (want != conv) set_compartment(GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION, want);
    if (button_) button_->update();
}

STDMETHODIMP TextService::OnChange(REFGUID guid) {
    // the taskbar's 中／英 indicator was clicked (or another program changed the mode)
    try {
        if (setting_compartment_) return S_OK;
        // Windows sets these again itself just after a program starts (to English / keyboard
        // off): right after Activate, the mode set there (開啟時的模式) wins over that
        // (Discord, Spotify do it only as their window first takes the focus, which can be much
        // later: started in the tray, opened a minute after. Until then, and for a moment after,
        // it is not the user: a Shift tap or the taskbar button is ours, never seen here)
        DWORD now = GetTickCount();
        DWORD since = now - activated_at_;
        bool fresh = since < 1500 || !first_focus_at_ || now - first_focus_at_ < 1000;
        std::string when = " " + std::to_string(since) + " ms after activate" + (fresh ? " (fresh)" : "");
        if (guid == GUID_COMPARTMENT_KEYBOARD_INPUTMODE_CONVERSION) {
            bool english = !(get_compartment(guid) & TF_CONVERSIONMODE_NATIVE);
            debug(std::string("conversion: ") + (english ? "english" : "native") + when);
            if (japanese_) {
                // 日文 (#36): the taskbar's 中／英 on the Japanese side changes nothing there (Ctrl+F2 leaves it):
                // the native mode is shown again
                if (english) update_mode_ui();
            } else if (fresh && english != english_) {
                update_mode_ui();
            } else if (english != english_) {
                english_ = english;
                if (button_) button_->update();
            }
        } else if (guid == GUID_COMPARTMENT_KEYBOARD_OPENCLOSE) {
            bool open = get_compartment(guid) != 0;
            debug(std::string("openclose: ") + (open ? "open" : "closed") + when);
            if (fresh && !open) set_compartment(guid, TRUE);
            if (button_) button_->update();
        }
    } catch (...) {
    }
    return S_OK;
}

void TextService::set_compartment(REFGUID guid, DWORD value) {
    ComPtr<ITfCompartmentMgr> mgr;
    ComPtr<ITfCompartment> comp;
    if (!thread_mgr_ || FAILED(thread_mgr_->QueryInterface(IID_PPV_ARGS(&mgr))) ||
        FAILED(mgr->GetCompartment(guid, &comp)))
        return;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = static_cast<LONG>(value);
    setting_compartment_ = true;
    comp->SetValue(client_id_, &v);
    setting_compartment_ = false;
}

DWORD TextService::get_compartment(REFGUID guid) {
    ComPtr<ITfCompartmentMgr> mgr;
    ComPtr<ITfCompartment> comp;
    if (!thread_mgr_ || FAILED(thread_mgr_->QueryInterface(IID_PPV_ARGS(&mgr))) ||
        FAILED(mgr->GetCompartment(guid, &comp)))
        return guid == GUID_COMPARTMENT_KEYBOARD_OPENCLOSE ? 1 : 0;
    VARIANT v;
    VariantInit(&v);
    if (FAILED(comp->GetValue(&v)) || v.vt != VT_I4) return guid == GUID_COMPARTMENT_KEYBOARD_OPENCLOSE ? 1 : 0;
    return static_cast<DWORD>(v.lVal);
}

void TextService::advise_compartment(REFGUID guid, DWORD& cookie, bool advise) {
    ComPtr<ITfCompartmentMgr> mgr;
    ComPtr<ITfCompartment> comp;
    ComPtr<ITfSource> source;
    if (!thread_mgr_ || FAILED(thread_mgr_->QueryInterface(IID_PPV_ARGS(&mgr))) ||
        FAILED(mgr->GetCompartment(guid, &comp)) || FAILED(comp->QueryInterface(IID_PPV_ARGS(&source))))
        return;
    if (advise) {
        source->AdviseSink(IID_ITfCompartmentEventSink, static_cast<ITfCompartmentEventSink*>(this), &cookie);
    } else if (cookie != TF_INVALID_COOKIE) {
        source->UnadviseSink(cookie);
        cookie = TF_INVALID_COOKIE;
    }
}

// ---- display attributes -------------------------------------------------------------------

STDMETHODIMP TextService::EnumDisplayAttributeInfo(IEnumTfDisplayAttributeInfo** out) {
    if (!out) return E_INVALIDARG;
    *out = new EnumAttributeInfo();
    return S_OK;
}

STDMETHODIMP TextService::GetDisplayAttributeInfo(REFGUID guid, ITfDisplayAttributeInfo** out) {
    if (!out) return E_INVALIDARG;
    *out = nullptr;
    if (guid != GUID_AttrInput) return E_INVALIDARG;
    *out = new AttributeInfo();
    return S_OK;
}

}  // namespace sz
