
#include <Windows.h>
#include "core/Name.hpp"
#include "core/Policy.hpp"
#include "core/Sites.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#ifdef LOGIN_RETRY_TRACE
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#endif

namespace ModAPI {
typedef void (*InitFunction)();
__declspec(dllimport) void AddPostInitFunction(InitFunction);
__declspec(dllimport) void AddDisposeFunction(InitFunction);
}

namespace {
using LoginFn = void(__thiscall*)(void*);
using ResultFn = void(__thiscall*)(void*, short);
using ResponseFn = bool(__thiscall*)(void*, int, void*, void*);
using SubmitFn = void(__thiscall*)(void*, const char*, const char*, const wchar_t*);
using CloseFn = void(__thiscall*)(void*, bool);
using ReleaseFn = int(__thiscall*)(void*);
using MessagesFn = void**(*)();
using SendFn = bool(__thiscall*)(void*, uint32_t, void*, void*);

struct Attempt {
    bool armed;
    unsigned retried;
    bool background;
    DWORD started;
    UINT_PTR timer;
    void* manager;
};

struct Answer {
    bool known;
    int transport;
    int status;
};

struct Hook {
    uint32_t slot;
    uint32_t function;
    void* replacement;
    bool installed;
};

uintptr_t gameBase;
DWORD gameThread;
void** requests;
Attempt attempt{};
Answer answer{};
LoginFn gameLogin;
CloseFn gameClose;
MessagesFn gameMessages;
void** connecting;
ResultFn gameResult;
ResponseFn gameResponse;
SubmitFn gameSubmit;
bool bareStatusLine;

void* At(uint32_t address) {
    return reinterpret_cast<void*>(gameBase + address - HostPreferredBase);
}

bool Readable(const void* p, size_t bytes) {
    uintptr_t cursor = reinterpret_cast<uintptr_t>(p), end = cursor + bytes;
    if (!p || end < cursor)
        return false;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(cursor), &info, sizeof(info)) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return false;
        uintptr_t next = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (next <= cursor)
            return false;
        cursor = next;
    }
    return true;
}

#ifdef LOGIN_RETRY_TRACE
HMODULE self;

void Trace(const char* format, ...) {
    char text[512];
    SYSTEMTIME now;
    GetLocalTime(&now);
    int used = snprintf(text, sizeof(text), "%04u-%02u-%02u %02u:%02u:%02u.%03u [%lu] ", now.wYear, now.wMonth,
                        now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, GetCurrentThreadId());
    va_list arguments;
    va_start(arguments, format);
    int added = vsnprintf(text + used, sizeof(text) - used - 2, format, arguments);
    va_end(arguments);
    used += added < 0 ? 0 : (added < int(sizeof(text) - used - 2) ? added : int(sizeof(text) - used - 3));
    text[used++] = '\r';
    text[used++] = '\n';
    wchar_t path[MAX_PATH];
    DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
    if (!length || length >= MAX_PATH - 4)
        return;
    wchar_t* dot = wcsrchr(path, L'.');
    wcscpy_s(dot ? dot : path + length, MAX_PATH - ((dot ? dot : path + length) - path), L".log");
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    WriteFile(file, text, DWORD(used), &written, nullptr);
    CloseHandle(file);
}

#define TRACE(...) Trace(__VA_ARGS__)
#else
#define TRACE(...) ((void)0)
#endif

void StopTimer() {
    if (attempt.timer)
        KillTimer(nullptr, attempt.timer);
    attempt.timer = 0;
}

const char* Text(void* manager, unsigned offset) {
    auto* text = reinterpret_cast<char**>(static_cast<char*>(manager) + offset);
    return text[0] && text[0] != text[1] && *text[0] ? text[0] : nullptr;
}

// Takes the Connecting window away as the game does before its message; the login goes on without it.
void CloseWindow() {
    if (!*connecting)
        return;
    gameClose(*connecting, false);
    if (void* window = *connecting) {
        *connecting = nullptr;
        (*static_cast<ReleaseFn**>(window))[1](window);
    }
}

// The game's screens learn of a login from the Connecting window: these two messages are its last ones after a login
// that worked, and the second puts the player's name in its place.
void TellScreens() {
    void** messages = gameMessages();
    if (!messages)
        return;
    auto send = reinterpret_cast<SendFn*>(*messages)[SendEntry];
    send(messages, ConnectedMessage, nullptr, nullptr);
    send(messages, LoginShownMessage, reinterpret_cast<void*>(1), nullptr);
}

void Finish(void* manager, short result) {
    bool alone = attempt.background && result == Policy::Success;
    attempt.armed = false;
    attempt.retried = 0;
    attempt.background = false;
    gameResult(manager, result);
    if (alone)
        TellScreens();
}

void CALLBACK OnTimer(HWND, UINT, UINT_PTR id, DWORD) {
    KillTimer(nullptr, id);
    if (id != attempt.timer)
        return;
    attempt.timer = 0;
    if (!attempt.armed)
        return;
    void* manager = attempt.manager;
    void* queue = *requests;
    const char* user = Text(manager, UserOffset);
    const char* password = Text(manager, PasswordOffset);
    if (!queue || !user || !password) {
        TRACE("the login is not sent again (queue %p, user %s, password %s)", queue, user ? "held" : "missing",
              password ? "held" : "missing");
        Finish(manager, Policy::Cancelled);
        return;
    }
    ++attempt.retried;
    TRACE("the login is sent again (%lu ms after the start)", GetTickCount() - attempt.started);
    gameSubmit(queue, user, password, nullptr);
}

void __fastcall OnLogin(void* manager, void*) {
    StopTimer();
    attempt = {true, 0, false, GetTickCount(), 0, manager};
    answer = {};
    TRACE("log in: a login begins");
    gameLogin(manager);
}

bool __fastcall OnResponse(void* job, void*, int transport, void* response, void* context) {
    int status = 0;
    if (response && Readable(static_cast<char*>(response) + StatusOffset, sizeof(status)))
        memcpy(&status, static_cast<char*>(response) + StatusOffset, sizeof(status));
    answer = {true, transport, status};
    TRACE("answer: transport %d, HTTP %d", transport, status);
    return gameResponse(job, transport, response, context);
}

void __fastcall OnResult(void* manager, void*, short result) {
    Answer last = answer;
    answer = {};
    StopTimer();
    if (result != Policy::Success && attempt.armed && last.known && GetCurrentThreadId() == gameThread) {
        DWORD elapsed = GetTickCount() - attempt.started;
        unsigned delay = Policy::Delay(result, last.transport, last.status, attempt.retried, elapsed);
        UINT_PTR timer = delay ? SetTimer(nullptr, 0, delay, OnTimer) : 0;
        if (timer) {
            TRACE("login result %d (transport %d, HTTP %d) after %lu ms: sent again in %u ms%s", result, last.transport,
                  last.status, elapsed, delay, attempt.background ? "" : ", from now on in the background");
            attempt.timer = timer;
            attempt.manager = manager;
            attempt.background = true;
            CloseWindow();
            return;
        }
    }
    TRACE("login result %d (transport %d, HTTP %d%s) after %lu ms, sent again %u times: %s%s%s", result, last.transport,
          last.status, last.known ? "" : ", no answer seen", GetTickCount() - attempt.started, attempt.retried,
          attempt.background && Policy::Temporary(result) ? "given up without a message" : "passed to the game",
          attempt.armed ? "" : "; no login was being watched",
          GetCurrentThreadId() == gameThread ? "" : "; not on the game's thread");
    // The player has long been playing offline: that the server stayed away is no news worth a message.
    if (attempt.background && Policy::Temporary(result))
        result = Policy::Cancelled;
    Finish(manager, result);
}

Hook hooks[] = {
    {LoginSlot, LoginFunction, reinterpret_cast<void*>(&OnLogin), false},
    {ResultSlot, ResultFunction, reinterpret_cast<void*>(&OnResult), false},
    {ResponseSlot, ResponseFunction, reinterpret_cast<void*>(&OnResponse), false},
};

bool HostMatches() {
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(gameBase);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(gameBase + dos->e_lfanew);
    unsigned size = nt->OptionalHeader.SizeOfImage;
    return nt->FileHeader.Machine == IMAGE_FILE_MACHINE_I386 && (size == HostImageSize || size == SteamHostImageSize) &&
           nt->FileHeader.TimeDateStamp == HostTimestamp;
}

bool CodeMatches() {
    for (const auto& s : kSignatures)
        if (!Readable(At(s.address), s.size) || memcmp(At(s.address), s.bytes, s.size))
            return false;
    for (const auto& s : kSlots)
        if (!Readable(At(s.address), sizeof(void*)) || *static_cast<void**>(At(s.address)) != At(s.function))
            return false;
    return true;
}

// The global whose address the game's code holds at operand.
void** Global(uint32_t operand) {
    uintptr_t global = 0;
    memcpy(&global, At(operand), sizeof(global));
    if (global < gameBase || global - gameBase > HostImageSize - sizeof(void*) || global % sizeof(void*) ||
        !Readable(reinterpret_cast<void*>(global), sizeof(void*)))
        return nullptr;
    return reinterpret_cast<void**>(global);
}

bool FindGlobals() {
    requests = Global(RequestsFunction + 1);
    connecting = Global(ConnectingRead + 2);
    return requests && connecting;
}

bool Write(uint32_t slot, void* value) {
    auto* target = static_cast<void**>(At(slot));
    DWORD old = 0;
    if (!VirtualProtect(target, sizeof(void*), PAGE_READWRITE, &old))
        return false;
    *target = value;
    VirtualProtect(target, sizeof(void*), old, &old);
    return true;
}

bool WriteCode(uint32_t address, unsigned char value) {
    auto* target = static_cast<unsigned char*>(At(address));
    DWORD old = 0;
    if (!VirtualProtect(target, 1, PAGE_EXECUTE_READWRITE, &old))
        return false;
    *target = value;
    VirtualProtect(target, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, 1);
    return true;
}

void Uninstall() {
    if (bareStatusLine && *static_cast<unsigned char*>(At(StatusLineLength)) == StatusLineBare)
        WriteCode(StatusLineLength, StatusLineWithPhrase);
    bareStatusLine = false;
    for (auto& h : hooks) {
        if (h.installed && *static_cast<void**>(At(h.slot)) == h.replacement)
            Write(h.slot, At(h.function));
        h.installed = false;
    }
}

bool Install() {
    gameLogin = reinterpret_cast<LoginFn>(At(LoginFunction));
    gameResult = reinterpret_cast<ResultFn>(At(ResultFunction));
    gameResponse = reinterpret_cast<ResponseFn>(At(ResponseFunction));
    gameSubmit = reinterpret_cast<SubmitFn>(At(SubmitFunction));
    gameClose = reinterpret_cast<CloseFn>(At(CloseFunction));
    gameMessages = reinterpret_cast<MessagesFn>(At(MessagesFunction));
    for (auto& h : hooks) {
        h.installed = Write(h.slot, h.replacement);
        if (!h.installed) {
            Uninstall();
            return false;
        }
    }
    bareStatusLine = WriteCode(StatusLineLength, StatusLineBare);
    if (!bareStatusLine)
        Uninstall();
    return bareStatusLine;
}

void Init() {
    gameBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    gameThread = GetCurrentThreadId();
    if (!HostMatches()) {
        MessageBoxW(nullptr,
                    L"" LOGIN_RETRY_NAME " could not start: this version of Spore is not supported. A login that "
                    L"fails is not tried again.\n\n" LOGIN_RETRY_NAME " supports only version 3.1.0.29 (October "
                    L"2024) of Spore Galactic Adventures, from GOG, Steam or the EA app. If your copy is older, update "
                    L"the game.",
                    ModNameWide, MB_OK | MB_ICONERROR);
        return;
    }
    if (!CodeMatches() || !FindGlobals() || !Install()) {
        TRACE("did not start: the game's login code is not the one it knows");
        MessageBoxW(nullptr,
                    L"" LOGIN_RETRY_NAME " could not start: the game's login code is not the one it knows, most "
                    L"likely because another mod has changed it. A login that fails is not tried again.",
                    ModNameWide, MB_OK | MB_ICONERROR);
        return;
    }
    TRACE("started (trace build); the game is at %p", reinterpret_cast<void*>(gameBase));
}

void Dispose() {
    TRACE("the game shuts down");
    StopTimer();
    attempt.armed = false;
    Uninstall();
}
}

BOOL WINAPI DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
#ifdef LOGIN_RETRY_TRACE
        self = h;
#endif
        DisableThreadLibraryCalls(h);
        ModAPI::AddPostInitFunction(Init);
        ModAPI::AddDisposeFunction(Dispose);
    }
    return TRUE;
}

