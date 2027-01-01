// VST3EditorHost — Standalone process that loads a VST3 plugin and shows its
// native editor UI. Launched as a subprocess by YAWN to completely isolate
// the plugin's Win32 message hooks from SDL's event processing.
//
// Communication with YAWN is via inherited stdin/stdout pipes:
//   stdin  (from YAWN):  "PARAM <id> <value>\n", "CLOSE\n"
//   stdout (to YAWN):    "PARAM <id> <value>\n", "READY\n"
//
// Usage: yawn_vst3_host.exe <vst3_path> <class_id> <window_title>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#endif

#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/gui/iplugview.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"

#include <string>
#include <vector>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

// ── Scan mode: enumerate a module's plugins as JSON on stdout ─────
//
//   yawn_vst3_host --scan <module_path>
//
// YAWN's VST3Scanner spawns this per module (see
// VST3Scanner::scanOutOfProcess). Loading a module runs its static
// initializers + factory queries, which a broken plugin can crash —
// in a subprocess that takes down only itself, never the host DAW
// (previously an in-process startup scan turned one crashy plugin
// into a launch-crash loop, made worse by the cache only being
// written after a *complete* scan).
//
// Output: one JSON array of plugin infos on stdout, exit 0.
// Failure: message on stderr, exit 1.

namespace {

std::string scanJsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

int runScanMode(const char* modulePath) {
    std::string error;
    auto module = VST3::Hosting::Module::create(modulePath, error);
    if (!module) {
        std::fprintf(stderr, "scan: failed to load '%s': %s\n",
                     modulePath, error.c_str());
        return 1;
    }

    auto& factory = module->getFactory();
    auto classInfos = factory.classInfos();

    std::string out = "[";
    bool first = true;
    for (const auto& ci : classInfos) {
        // Only list audio processor classes (same filter as
        // VST3ModuleHandle::enumerate in the main app).
        if (ci.category() != "Audio Module Class") continue;

        bool isInstrument = false;
        for (const auto& s : ci.subCategories()) {
            if (s == "Instrument") { isInstrument = true; break; }
        }
        const std::string uid =
            VST3::UID::fromTUID(ci.ID().data()).toString(false);

        if (!first) out += ",";
        first = false;
        out += "\n{\"name\":\""            + scanJsonEscape(ci.name())
             + "\",\"vendor\":\""          + scanJsonEscape(ci.vendor())
             + "\",\"version\":\""         + scanJsonEscape(ci.version())
             + "\",\"category\":\""        + scanJsonEscape(ci.category())
             + "\",\"subcategories\":\""   + scanJsonEscape(ci.subCategoriesString())
             + "\",\"classID\":\""         + scanJsonEscape(uid)
             + "\",\"modulePath\":\""      + scanJsonEscape(modulePath)
             + "\",\"isInstrument\":"      + (isInstrument ? "true" : "false")
             + "}";
    }
    out += "\n]\n";

    std::fputs(out.c_str(), stdout);
    std::fflush(stdout);
    return 0;
}

} // namespace

#ifdef _WIN32

using namespace Steinberg;

#ifdef YAWN_HAS_ARA
#include "vst3/ARAHost.h"
#endif

static Vst::HostApplication g_hostApp;
static HANDLE g_hStdout = INVALID_HANDLE_VALUE;
static IPtr<Vst::IEditController> g_controller;
static IPtr<Vst::IComponent> g_component;
static HWND g_mainHwnd = nullptr;
#ifdef YAWN_HAS_ARA
#include "vst3/ARAHost.h"
static std::unique_ptr<yawn::vst3::ARAHost> g_araHost;
#endif

#define WM_PIPE_PARAM  (WM_APP + 1)
#define WM_SYNC_PARAMS (WM_APP + 2)

// ── Simple MemoryStream for IBStream serialization ──

class MemoryStream : public IBStream {
public:
    MemoryStream() = default;
    explicit MemoryStream(const std::vector<uint8_t>& data) : m_data(data) {}
    tresult PLUGIN_API read(void* buffer, int32 numBytes, int32* numBytesRead) override {
        int32 avail = static_cast<int32>(m_data.size()) - m_pos;
        int32 toRead = (numBytes < avail) ? numBytes : avail;
        if (toRead > 0) { std::memcpy(buffer, m_data.data() + m_pos, toRead); m_pos += toRead; }
        if (numBytesRead) *numBytesRead = toRead;
        return kResultOk;
    }
    tresult PLUGIN_API write(void* buffer, int32 numBytes, int32* numBytesWritten) override {
        if (numBytes <= 0) { if (numBytesWritten) *numBytesWritten = 0; return kResultOk; }
        auto newSize = m_pos + numBytes;
        if (newSize > static_cast<int32>(m_data.size())) m_data.resize(newSize);
        std::memcpy(m_data.data() + m_pos, buffer, numBytes);
        m_pos += numBytes;
        if (numBytesWritten) *numBytesWritten = numBytes;
        return kResultOk;
    }
    tresult PLUGIN_API seek(int64 pos, int32 mode, int64* result) override {
        int64 newPos = 0;
        switch (mode) {
            case kIBSeekSet: newPos = pos; break;
            case kIBSeekCur: newPos = m_pos + pos; break;
            case kIBSeekEnd: newPos = static_cast<int64>(m_data.size()) + pos; break;
            default: return kInvalidArgument;
        }
        if (newPos < 0) return kInvalidArgument;
        m_pos = static_cast<int32>(newPos);
        if (result) *result = m_pos;
        return kResultOk;
    }
    tresult PLUGIN_API tell(int64* pos) override {
        if (pos) *pos = m_pos;
        return kResultOk;
    }
    uint32 PLUGIN_API addRef() override { return ++m_refCount; }
    uint32 PLUGIN_API release() override {
        auto r = --m_refCount;
        if (r == 0) delete this;
        return r;
    }
    tresult PLUGIN_API queryInterface(const TUID, void** obj) override {
        if (obj) *obj = nullptr;
        return kNoInterface;
    }
    const std::vector<uint8_t>& data() const { return m_data; }
private:
    std::vector<uint8_t> m_data;
    int32 m_pos = 0;
    std::atomic<int32> m_refCount{1};
};

// ── Hex encoding helpers ──

static std::string toHex(const std::vector<uint8_t>& data) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(data.size() * 2);
    for (uint8_t b : data) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0xF]);
    }
    return out;
}

// ── Write a line to stdout pipe (loops until all bytes are written) ──

static void writePipe(const char* data, int len) {
    if (g_hStdout == INVALID_HANDLE_VALUE || len <= 0) return;
    int off = 0;
    while (off < len) {
        DWORD written = 0;
        if (!WriteFile(g_hStdout, data + off, static_cast<DWORD>(len - off), &written, nullptr) || written == 0)
            break;
        off += static_cast<int>(written);
    }
}

static std::string writeTempStateFile(const char* tag, const std::vector<uint8_t>& data) {
    static std::atomic<uint64_t> seq{0};
    auto path = std::filesystem::temp_directory_path() /
                ("yawn_vst3_" + std::string(tag) + "_" +
                 std::to_string(GetCurrentProcessId()) + "_" +
                 std::to_string(++seq) + ".bin");
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) return {};
    ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return ofs.good() ? path.string() : std::string{};
}

// ── Send full component state (inline hex for small states, temp file for large) ──

static void sendState() {
    if (!g_component) return;

    auto* stream = new MemoryStream();
    if (g_component->getState(static_cast<IBStream*>(stream)) == kResultOk &&
        !stream->data().empty()) {
        if (stream->data().size() > 16384) {
            std::string path = writeTempStateFile("state", stream->data());
            if (!path.empty()) {
                std::string msg = "STATEFILE " + path + "\n";
                writePipe(msg.c_str(), static_cast<int>(msg.size()));
            }
        } else {
            std::string hex = toHex(stream->data());
            std::string msg = "STATE " + hex + "\n";
            writePipe(msg.c_str(), static_cast<int>(msg.size()));
        }
    }
    stream->release();

#ifdef YAWN_HAS_ARA
    if (g_araHost && g_araHost->isBound()) {
        std::vector<uint8_t> araBytes;
        if (g_araHost->storeArchive(araBytes) && !araBytes.empty()) {
            if (araBytes.size() > 16384) {
                std::string path = writeTempStateFile("ara", araBytes);
                if (!path.empty()) {
                    std::string msg = "ARASTATEFILE " + path + "\n";
                    writePipe(msg.c_str(), static_cast<int>(msg.size()));
                }
            } else {
                std::string msg = "ARASTATE " + toHex(araBytes) + "\n";
                writePipe(msg.c_str(), static_cast<int>(msg.size()));
            }
        }
    }
#endif
}

// ── IComponentHandler — receives parameter changes from the plugin editor ──
// Also implements IComponentHandler2 for preset/dirty notifications

class EditorComponentHandler : public Vst::IComponentHandler,
                                public Vst::IComponentHandler2 {
public:
    tresult PLUGIN_API beginEdit(Vst::ParamID /*id*/) override { return kResultOk; }

    tresult PLUGIN_API performEdit(Vst::ParamID id, Vst::ParamValue value) override {
        char buf[128];
        int len = snprintf(buf, sizeof(buf), "PARAM %u %.15g\n",
                           static_cast<unsigned>(id), value);
        writePipe(buf, len);
        return kResultOk;
    }

    tresult PLUGIN_API endEdit(Vst::ParamID /*id*/) override { return kResultOk; }

    tresult PLUGIN_API restartComponent(int32 flags) override {
        if ((flags & Steinberg::Vst::RestartFlags::kParamValuesChanged) && g_mainHwnd) {
            // Defer param sync — let plugin finish updating its internal state first
            PostMessageW(g_mainHwnd, WM_SYNC_PARAMS, 0, 0);
        }
        return kResultOk;
    }

    // IComponentHandler2
    tresult PLUGIN_API setDirty(TBool state) override {
        if (state && g_mainHwnd) {
            PostMessageW(g_mainHwnd, WM_SYNC_PARAMS, 0, 0);
        }
        return kResultOk;
    }

    tresult PLUGIN_API requestOpenEditor(FIDString /*name*/) override { return kResultOk; }
    tresult PLUGIN_API startGroupEdit() override { return kResultOk; }
    tresult PLUGIN_API finishGroupEdit() override { return kResultOk; }

    uint32 PLUGIN_API addRef() override { return 1; }
    uint32 PLUGIN_API release() override { return 1; }
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (!obj) return kInvalidArgument;
        *obj = nullptr;
        if (FUnknownPrivate::iidEqual(iid, Vst::IComponentHandler::iid) ||
            FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
            *obj = static_cast<Vst::IComponentHandler*>(this);
            return kResultOk;
        }
        if (FUnknownPrivate::iidEqual(iid, Vst::IComponentHandler2::iid)) {
            *obj = static_cast<Vst::IComponentHandler2*>(this);
            return kResultOk;
        }
        return kNoInterface;
    }
};

static EditorComponentHandler g_componentHandler;

// ── IPlugFrame adapter ──

class PlugFrameAdapter : public IPlugFrame {
public:
    explicit PlugFrameAdapter(HWND hwnd) : m_hwnd(hwnd) {}

    tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* newSize) override {
        if (!m_hwnd || !newSize) return kInvalidArgument;
        int w = newSize->getWidth();
        int h = newSize->getHeight();
        DWORD style = static_cast<DWORD>(GetWindowLongPtrW(m_hwnd, GWL_STYLE));
        RECT rc = {0, 0, w, h};
        AdjustWindowRect(&rc, style, FALSE);
        SetWindowPos(m_hwnd, nullptr, 0, 0,
                     rc.right - rc.left, rc.bottom - rc.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (view) view->onSize(newSize);
        return kResultOk;
    }

    uint32 PLUGIN_API addRef() override { return ++m_refCount; }
    uint32 PLUGIN_API release() override {
        auto r = --m_refCount;
        if (r == 0) delete this;
        return r;
    }
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (!obj) return kInvalidArgument;
        *obj = nullptr;
        if (FUnknownPrivate::iidEqual(iid, IPlugFrame::iid) ||
            FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
            addRef();
            *obj = static_cast<IPlugFrame*>(this);
            return kResultOk;
        }
        return kNoInterface;
    }

private:
    HWND m_hwnd = nullptr;
    std::atomic<int32> m_refCount{1};
};

// ── Window ──

static const wchar_t* kClassName = L"YawnVST3EditorHost";

struct ParamMsg {
    Vst::ParamID id;
    double value;
};

static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLOSE:
            PostQuitMessage(0);
            return 0;
        case WM_PIPE_PARAM: {
            auto* pm = reinterpret_cast<ParamMsg*>(lp);
            if (g_controller && pm) {
                g_controller->setParamNormalized(pm->id, pm->value);
            }
            delete pm;
            return 0;
        }
        case WM_SYNC_PARAMS:
            sendState();
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ── Pipe reader thread — reads from stdin, posts messages to main thread ──

static DWORD WINAPI pipeReaderThread(LPVOID param) {
    HANDLE hStdin = static_cast<HANDLE>(param);
    char buf[4096];
    std::string readBuf;

    while (true) {
        DWORD bytesRead = 0;
        if (!ReadFile(hStdin, buf, sizeof(buf) - 1, &bytesRead, nullptr) || bytesRead == 0)
            break;

        readBuf.append(buf, bytesRead);
        size_t pos;
        while ((pos = readBuf.find('\n')) != std::string::npos) {
            std::string line = readBuf.substr(0, pos);
            readBuf.erase(0, pos + 1);

            if (line.size() > 6 && line[0] == 'P' && line[1] == 'A') {
                // "PARAM <id> <value>"
                auto* pm = new ParamMsg;
                unsigned rawId = 0;
                if (sscanf(line.c_str() + 6, "%u %lf", &rawId, &pm->value) == 2) {
                    pm->id = static_cast<Vst::ParamID>(rawId);
                    PostMessageW(g_mainHwnd, WM_PIPE_PARAM, 0, reinterpret_cast<LPARAM>(pm));
                } else {
                    delete pm;
                }
            } else if (line == "CLOSE") {
                PostMessageW(g_mainHwnd, WM_CLOSE, 0, 0);
            }
        }
    }
    return 0;
}

// ── Main ──

int main(int argc, char* argv[]) {
    // Scan mode: enumerate a module's plugins as JSON and exit —
    // see runScanMode above. Checked before the editor usage gate.
    if (argc == 3 && std::strcmp(argv[1], "--scan") == 0)
        return runScanMode(argv[2]);

    if (argc < 4) {
        fprintf(stderr, "Usage: yawn_vst3_host <vst3_path> <class_id> <window_title>\n"
                        "       yawn_vst3_host --scan <vst3_path>\n");
        return 1;
    }

    std::string vst3Path = argv[1];
    std::string classIdHex = argv[2];
    std::string windowTitle = argv[3];

    // Get pipe handles (inherited from parent via stdin/stdout redirection)
    HANDLE hStdin = GetStdHandle(STD_INPUT_HANDLE);
    g_hStdout = GetStdHandle(STD_OUTPUT_HANDLE);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Load VST3 module
    std::string error;
    auto module = VST3::Hosting::Module::create(vst3Path, error);
    if (!module) {
        fprintf(stderr, "Failed to load '%s': %s\n", vst3Path.c_str(), error.c_str());
        CoUninitialize();
        return 1;
    }

    // Parse class ID
    auto optUid = VST3::UID::fromString(classIdHex, false);
    if (!optUid) {
        fprintf(stderr, "Invalid class ID: %s\n", classIdHex.c_str());
        CoUninitialize();
        return 1;
    }
    auto uid = *optUid;

    // Create component
    auto& factory = module->getFactory();
    auto component = factory.createInstance<Vst::IComponent>(uid);
    if (!component) {
        fprintf(stderr, "Failed to create component\n");
        CoUninitialize();
        return 1;
    }
    component->initialize(&g_hostApp);
    g_component = component;

#ifdef YAWN_HAS_ARA
    g_araHost = yawn::vst3::ARAHost::tryBind(module, component.get());
    if (g_araHost) {
        yawn::vst3::ARAPlaybackCallbacks cbs;
        cbs.onStartPlayback = []() {
            sendState();
            writePipe("ARAPLAY\n", 8);
        };
        cbs.onStopPlayback = []() {
            writePipe("ARASTOP\n", 8);
        };
        cbs.onSetPlaybackPosition = [](double sec) {
            char buf[64];
            int len = std::snprintf(buf, sizeof(buf), "ARASEEK %.9f\n", sec);
            if (len > 0) writePipe(buf, len);
        };
        g_araHost->setPlaybackCallbacks(std::move(cbs));
    }
#endif

    // Get controller (may be same object or separate)
    bool controllerIsComponent = false;

    if (component->queryInterface(Vst::IEditController::iid,
                                   reinterpret_cast<void**>(&g_controller)) == kResultOk) {
        controllerIsComponent = true;
    } else {
        TUID controllerCID;
        if (component->getControllerClassId(controllerCID) == kResultOk) {
            g_controller = factory.createInstance<Vst::IEditController>(
                VST3::UID::fromTUID(controllerCID));
            if (g_controller) {
                g_controller->initialize(&g_hostApp);
            }
        }
    }

    if (!g_controller) {
        fprintf(stderr, "Failed to get controller\n");
        component->terminate();
        CoUninitialize();
        return 1;
    }

    // Set component handler so we receive performEdit/restartComponent callbacks
    g_controller->setComponentHandler(&g_componentHandler);

    // Create editor view
    auto* rawView = g_controller->createView(Vst::ViewType::kEditor);
    if (!rawView) {
        fprintf(stderr, "Plugin has no editor view\n");
        if (!controllerIsComponent) g_controller->terminate();
        component->terminate();
        CoUninitialize();
        return 1;
    }
    auto plugView = owned(rawView);

    if (plugView->isPlatformTypeSupported(kPlatformTypeHWND) != kResultOk) {
        fprintf(stderr, "Plugin does not support HWND\n");
        if (!controllerIsComponent) g_controller->terminate();
        component->terminate();
        CoUninitialize();
        return 1;
    }

    // Query preferred size
    ViewRect viewRect = {};
    if (plugView->getSize(&viewRect) != kResultOk) {
        viewRect.right = 800;
        viewRect.bottom = 600;
    }
    int w = viewRect.getWidth();
    int h = viewRect.getHeight();
    if (w <= 0 || h <= 0) { w = 800; h = 600; }

    // Register window class
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    // Convert title to wide string
    int wLen = MultiByteToWideChar(CP_UTF8, 0, windowTitle.c_str(), -1, nullptr, 0);
    std::wstring wTitle(wLen, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, windowTitle.c_str(), -1, &wTitle[0], wLen);

    // Create window
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rc = {0, 0, w, h};
    AdjustWindowRect(&rc, style, FALSE);

    HWND hwnd = CreateWindowExW(
        0, kClassName, wTitle.c_str(), style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInst, nullptr);

    if (!hwnd) {
        fprintf(stderr, "Failed to create window\n");
        if (!controllerIsComponent) g_controller->terminate();
        component->terminate();
        CoUninitialize();
        return 1;
    }

    g_mainHwnd = hwnd;

    // Attach plugin view
    auto plugFrame = owned(new PlugFrameAdapter(hwnd));
    plugView->setFrame(plugFrame.get());

    auto result = plugView->attached(hwnd, kPlatformTypeHWND);
    if (result != kResultOk) {
        fprintf(stderr, "Failed to attach view (result=%d)\n", (int)result);
        DestroyWindow(hwnd);
        if (!controllerIsComponent) g_controller->terminate();
        component->terminate();
        CoUninitialize();
        return 1;
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    // Start pipe reader thread
    HANDLE hReaderThread = nullptr;
    if (hStdin != INVALID_HANDLE_VALUE) {
        hReaderThread = CreateThread(nullptr, 0, pipeReaderThread, hStdin, 0, nullptr);
    }

    // Signal parent that we're ready
    writePipe("READY\n", 6);

    // ── Message loop ──
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // ── Cleanup ──
    // Stop reader thread first (close stdin to unblock ReadFile)
    if (hReaderThread) {
        CancelSynchronousIo(hReaderThread);
        CloseHandle(hStdin);
        hStdin = INVALID_HANDLE_VALUE;
        WaitForSingleObject(hReaderThread, 2000);
        CloseHandle(hReaderThread);
        hReaderThread = nullptr;
    }

    // Drain any remaining messages (pending WM_PIPE_PARAM)
    MSG cleanupMsg;
    while (PeekMessageW(&cleanupMsg, hwnd, 0, 0, PM_REMOVE)) {
        if (cleanupMsg.message == WM_PIPE_PARAM) {
            delete reinterpret_cast<ParamMsg*>(cleanupMsg.lParam);
        }
    }

    // Detach plugin view before destroying window
    if (plugView) {
        plugView->removed();
        plugView->setFrame(nullptr);
        plugView = nullptr;
    }
    plugFrame = nullptr;

    DestroyWindow(hwnd);
    g_mainHwnd = nullptr;

    g_controller->setComponentHandler(nullptr);
    disconnectPoints();
#ifdef YAWN_HAS_ARA
    g_araHost.reset();
#endif
    if (!controllerIsComponent) g_controller->terminate();
    component->terminate();
    g_controller = nullptr;
    g_component = nullptr;
    component = nullptr;
    module = nullptr;

    CoUninitialize();
    return 0;
}

#elif defined(__linux__)

#include "public.sdk/source/vst/hosting/connectionproxy.h"
#include "public.sdk/source/vst/hosting/pluginterfacesupport.h"
#include "pluginterfaces/vst/ivstmessage.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <cerrno>
#include <cstring>
#include <vector>
#include <atomic>
#include <chrono>
#include <algorithm>

using namespace Steinberg;

#ifdef YAWN_HAS_ARA
#include "vst3/ARAHost.h"
#endif

// ── Forward decls ──
class RunLoopImpl;
static RunLoopImpl* runLoop();

// ── HostApplication that also exposes Linux::IRunLoop ──
// Surge XT (and other JUCE-based plugins) query the host context for IRunLoop
// during initialize() / createView(), before any editor attachment — so we
// must provide it here, not only via IPlugFrame. We also advertise IRunLoop
// via the host's IPlugInterfaceSupport so the plugin's isPlugInterfaceSupported
// check returns true.
class HostAppWithRunLoop : public Vst::HostApplication {
public:
    HostAppWithRunLoop() {
        if (auto* pis = getPlugInterfaceSupport())
            pis->addPlugInterfaceSupported(Linux::IRunLoop::iid);
    }
    tresult PLUGIN_API queryInterface(const char* iid, void** obj) override {
        if (FUnknownPrivate::iidEqual(iid, Linux::IRunLoop::iid)) {
            *obj = reinterpret_cast<Linux::IRunLoop*>(runLoop());
            return kResultOk;
        }
        return Vst::HostApplication::queryInterface(iid, obj);
    }
};

// ── Globals ──
static HostAppWithRunLoop g_hostApp;
static IPtr<Vst::IEditController> g_controller;
static IPtr<Vst::IComponent> g_component;
static Display* g_display = nullptr;
static ::Window g_window = 0;
static ::Atom g_wmDeleteAtom = 0;
static const int g_stdoutFd = STDOUT_FILENO;
static const int g_stdinFd = STDIN_FILENO;
static volatile bool g_quit = false;
static std::vector<uint8_t> g_lastSentState;
#ifdef YAWN_HAS_ARA
static std::unique_ptr<yawn::vst3::ARAHost> g_araHost;
static std::vector<yawn::vst3::ARAClipDescriptor> g_pendingAraClips;
static std::vector<uint8_t> g_lastSentAraState;
#endif

// ── MemoryStream ──
class MemoryStream : public IBStream {
public:
    MemoryStream() = default;
    explicit MemoryStream(const std::vector<uint8_t>& data) : m_data(data) {}
    tresult PLUGIN_API read(void* buffer, int32 numBytes, int32* numBytesRead) override {
        int32 avail = static_cast<int32>(m_data.size()) - m_pos;
        int32 toRead = (numBytes < avail) ? numBytes : avail;
        if (toRead > 0) { std::memcpy(buffer, m_data.data() + m_pos, toRead); m_pos += toRead; }
        if (numBytesRead) *numBytesRead = toRead;
        return kResultOk;
    }
    tresult PLUGIN_API write(void* buffer, int32 numBytes, int32* numBytesWritten) override {
        if (numBytes <= 0) { if (numBytesWritten) *numBytesWritten = 0; return kResultOk; }
        auto newSize = m_pos + numBytes;
        if (newSize > static_cast<int32>(m_data.size())) m_data.resize(newSize);
        std::memcpy(m_data.data() + m_pos, buffer, numBytes);
        m_pos += numBytes;
        if (numBytesWritten) *numBytesWritten = numBytes;
        return kResultOk;
    }
    tresult PLUGIN_API seek(int64 pos, int32 mode, int64* result) override {
        int64 newPos = 0;
        switch (mode) {
            case kIBSeekSet: newPos = pos; break;
            case kIBSeekCur: newPos = m_pos + pos; break;
            case kIBSeekEnd: newPos = static_cast<int64>(m_data.size()) + pos; break;
            default: return kInvalidArgument;
        }
        if (newPos < 0) return kInvalidArgument;
        m_pos = static_cast<int32>(newPos);
        if (result) *result = m_pos;
        return kResultOk;
    }
    tresult PLUGIN_API tell(int64* pos) override { if (pos) *pos = m_pos; return kResultOk; }
    uint32 PLUGIN_API addRef() override { return ++m_refCount; }
    uint32 PLUGIN_API release() override {
        auto r = --m_refCount;
        if (r == 0) delete this;
        return r;
    }
    tresult PLUGIN_API queryInterface(const TUID, void** obj) override {
        if (obj) *obj = nullptr;
        return kNoInterface;
    }
    const std::vector<uint8_t>& data() const { return m_data; }
private:
    std::vector<uint8_t> m_data;
    int32 m_pos = 0;
    std::atomic<int32> m_refCount{1};
};

static std::string toHex(const std::vector<uint8_t>& data) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(data.size() * 2);
    for (uint8_t b : data) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0xF]);
    }
    return out;
}

static void writePipe(const char* data, int len) {
    int off = 0;
    while (off < len) {
        ssize_t r = ::write(g_stdoutFd, data + off, static_cast<size_t>(len - off));
        if (r > 0) {
            off += static_cast<int>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        break;
    }
}

static std::string writeTempStateFile(const char* tag, const std::vector<uint8_t>& data) {
    static std::atomic<uint64_t> seq{0};
    auto path = std::filesystem::temp_directory_path() /
                ("yawn_vst3_" + std::string(tag) + "_" +
                 std::to_string(static_cast<long>(::getpid())) + "_" +
                 std::to_string(++seq) + ".bin");
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) return {};
    ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return ofs.good() ? path.string() : std::string{};
}

static void sendState() {
    if (!g_component) return;
    auto* stream = new MemoryStream();
    if (g_component->getState(static_cast<IBStream*>(stream)) == kResultOk &&
        !stream->data().empty()) {
        if (stream->data() != g_lastSentState) {
            g_lastSentState = stream->data();
            if (stream->data().size() > 16384) {
                std::string path = writeTempStateFile("state", stream->data());
                if (!path.empty()) {
                    std::string msg = "STATEFILE " + path + "\n";
                    writePipe(msg.c_str(), static_cast<int>(msg.size()));
                }
            } else {
                std::string hex = toHex(stream->data());
                std::string msg = "STATE " + hex + "\n";
                writePipe(msg.c_str(), static_cast<int>(msg.size()));
            }
        }
    }
    stream->release();

#ifdef YAWN_HAS_ARA
    if (g_araHost && g_araHost->isBound()) {
        std::vector<uint8_t> araBytes;
        if (g_araHost->storeArchive(araBytes) && !araBytes.empty() &&
            araBytes != g_lastSentAraState) {
            g_lastSentAraState = araBytes;
            if (araBytes.size() > 16384) {
                std::string path = writeTempStateFile("ara", araBytes);
                if (!path.empty()) {
                    std::string msg = "ARASTATEFILE " + path + "\n";
                    writePipe(msg.c_str(), static_cast<int>(msg.size()));
                }
            } else {
                std::string msg = "ARASTATE " + toHex(araBytes) + "\n";
                writePipe(msg.c_str(), static_cast<int>(msg.size()));
            }
        }
    }
#endif
}

// ── IRunLoop impl (static-lifetime singleton) ──
class RunLoopImpl : public Linux::IRunLoop {
public:
    struct EHandler { Linux::IEventHandler* handler; Linux::FileDescriptor fd; };
    struct Timer    { Linux::ITimerHandler* handler; Linux::TimerInterval intervalMs; int64_t nextFireMs; };

    tresult PLUGIN_API registerEventHandler(Linux::IEventHandler* handler,
                                             Linux::FileDescriptor fd) override {
        if (!handler) return kInvalidArgument;
        m_eventHandlers.push_back({handler, fd});
        return kResultOk;
    }
    tresult PLUGIN_API unregisterEventHandler(Linux::IEventHandler* handler) override {
        if (!handler) return kInvalidArgument;
        m_eventHandlers.erase(
            std::remove_if(m_eventHandlers.begin(), m_eventHandlers.end(),
                [handler](const EHandler& e) { return e.handler == handler; }),
            m_eventHandlers.end());
        return kResultOk;
    }
    tresult PLUGIN_API registerTimer(Linux::ITimerHandler* handler,
                                      Linux::TimerInterval ms) override {
        if (!handler || ms == 0) return kInvalidArgument;
        m_timers.push_back({handler, ms, nowMs() + static_cast<int64_t>(ms)});
        return kResultOk;
    }
    tresult PLUGIN_API unregisterTimer(Linux::ITimerHandler* handler) override {
        if (!handler) return kInvalidArgument;
        m_timers.erase(
            std::remove_if(m_timers.begin(), m_timers.end(),
                [handler](const Timer& t) { return t.handler == handler; }),
            m_timers.end());
        return kResultOk;
    }

    uint32 PLUGIN_API addRef() override { return 1000; }   // static lifetime
    uint32 PLUGIN_API release() override { return 1000; }
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (!obj) return kInvalidArgument;
        *obj = nullptr;
        if (FUnknownPrivate::iidEqual(iid, Linux::IRunLoop::iid) ||
            FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
            *obj = static_cast<Linux::IRunLoop*>(this);
            return kResultOk;
        }
        return kNoInterface;
    }

    static int64_t nowMs() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }

    std::vector<EHandler> m_eventHandlers;
    std::vector<Timer>    m_timers;
};

static RunLoopImpl g_runLoop;
static RunLoopImpl* runLoop() { return &g_runLoop; }

// ── IPlugFrame — delegates IRunLoop queries to the singleton ──
class XPlugFrame : public IPlugFrame {
public:
    XPlugFrame(Display* d, ::Window w) : m_display(d), m_window(w) {}

    tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* newSize) override {
        if (!newSize) return kInvalidArgument;
        unsigned int w = static_cast<unsigned int>(std::max(1, newSize->getWidth()));
        unsigned int h = static_cast<unsigned int>(std::max(1, newSize->getHeight()));
        XResizeWindow(m_display, m_window, w, h);
        XFlush(m_display);
        if (view) view->onSize(newSize);
        return kResultOk;
    }

    uint32 PLUGIN_API addRef() override { return ++m_refCount; }
    uint32 PLUGIN_API release() override {
        auto r = --m_refCount;
        if (r == 0) delete this;
        return r;
    }
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (!obj) return kInvalidArgument;
        *obj = nullptr;
        if (FUnknownPrivate::iidEqual(iid, IPlugFrame::iid) ||
            FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
            addRef(); *obj = static_cast<IPlugFrame*>(this); return kResultOk;
        }
        if (FUnknownPrivate::iidEqual(iid, Linux::IRunLoop::iid)) {
            std::fprintf(stderr, "[yawn_vst3_host] PlugFrame queried for IRunLoop — returning it\n");
            *obj = static_cast<Linux::IRunLoop*>(&g_runLoop);
            return kResultOk;
        }
        std::fprintf(stderr, "[yawn_vst3_host] PlugFrame queried for unknown IID\n");
        return kNoInterface;
    }

private:
    Display* m_display;
    ::Window m_window;
    std::atomic<int32> m_refCount{1};
};

static IPtr<XPlugFrame> g_plugFrame;

// ── IComponentHandler ──
class EditorComponentHandler : public Vst::IComponentHandler,
                                public Vst::IComponentHandler2 {
public:
    tresult PLUGIN_API beginEdit(Vst::ParamID) override { return kResultOk; }
    tresult PLUGIN_API performEdit(Vst::ParamID id, Vst::ParamValue value) override {
        char buf[128];
        int len = std::snprintf(buf, sizeof(buf), "PARAM %u %.15g\n",
                                static_cast<unsigned>(id), value);
        if (len > 0) writePipe(buf, len);
        return kResultOk;
    }
    tresult PLUGIN_API endEdit(Vst::ParamID) override { return kResultOk; }
    tresult PLUGIN_API restartComponent(int32 flags) override {
        if (flags & Steinberg::Vst::RestartFlags::kParamValuesChanged) sendState();
        return kResultOk;
    }
    tresult PLUGIN_API setDirty(TBool state) override {
        if (state) sendState();
        return kResultOk;
    }
    tresult PLUGIN_API requestOpenEditor(FIDString) override { return kResultOk; }
    tresult PLUGIN_API startGroupEdit() override { return kResultOk; }
    tresult PLUGIN_API finishGroupEdit() override { return kResultOk; }
    uint32 PLUGIN_API addRef() override { return 1; }
    uint32 PLUGIN_API release() override { return 1; }
    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
        if (!obj) return kInvalidArgument;
        *obj = nullptr;
        if (FUnknownPrivate::iidEqual(iid, Vst::IComponentHandler::iid) ||
            FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
            *obj = static_cast<Vst::IComponentHandler*>(this); return kResultOk;
        }
        if (FUnknownPrivate::iidEqual(iid, Vst::IComponentHandler2::iid)) {
            *obj = static_cast<Vst::IComponentHandler2*>(this); return kResultOk;
        }
        return kNoInterface;
    }
};
static EditorComponentHandler g_componentHandler;

// ── stdin command parser ──
static std::string g_stdinBuf;

static bool decodeHex(const std::string& hex, std::vector<uint8_t>& out) {
    if (hex.size() % 2 != 0 || hex.size() > (size_t)64 * 1024 * 1024) return false;
    out.clear();
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        unsigned byte = 0;
        if (std::sscanf(hex.c_str() + i, "%2x", &byte) != 1) return false;
        out.push_back(static_cast<uint8_t>(byte));
    }
    return true;
}

static void applyProcessorState(const std::vector<uint8_t>& data) {
    if (!g_component || data.empty()) return;
    auto* s = new MemoryStream(data);
    Steinberg::IPtr<Steinberg::IBStream> sp(s, false);
    if (g_component->setState(sp) != Steinberg::kResultOk) return;
    g_lastSentState = data;
    if (g_controller) {
        auto* s2 = new MemoryStream(data);
        Steinberg::IPtr<Steinberg::IBStream> sp2(s2, false);
        g_controller->setComponentState(sp2);
    }
}

static void applyControllerState(const std::vector<uint8_t>& data) {
    if (!g_controller || data.empty()) return;
    auto* s = new MemoryStream(data);
    Steinberg::IPtr<Steinberg::IBStream> sp(s, false);
    g_controller->setState(sp);
}

static bool readStateFile(const std::string& path, std::vector<uint8_t>& out) {
    out.clear();
    if (path.empty()) return false;
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    auto sz = ifs.tellg();
    if (sz <= 0 || sz > 256LL * 1024 * 1024) return false;
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(out.data()), sz)) {
        out.clear();
        return false;
    }
    return !out.empty();
}

static void handleStdinLine(const std::string& line) {
    if (line.size() > 6 && line[0] == 'P' && line[1] == 'A') {
        unsigned rawId = 0;
        double value = 0.0;
        if (std::sscanf(line.c_str() + 6, "%u %lf", &rawId, &value) == 2) {
            if (g_controller) {
                g_controller->setParamNormalized(static_cast<Vst::ParamID>(rawId), value);
            }
        }
    } else if (line.rfind("ARACLIP ", 0) == 0) {
#ifdef YAWN_HAS_ARA
        // "ARACLIP <id> <sr> <startSec> <durSec> <srcStartSec> <rawPath>"
        char idBuf[256] = {};
        double sr = 44100.0, startSec = 0.0, durSec = 0.0, srcStartSec = 0.0;
        int pathOffset = 0;
        if (std::sscanf(line.c_str() + 8, "%255s %lf %lf %lf %lf %n",
                        idBuf, &sr, &startSec, &durSec, &srcStartSec, &pathOffset) >= 5 &&
            pathOffset > 0) {
            std::string rawPath = line.substr(8 + static_cast<size_t>(pathOffset));
            double fileSr = sr;
            if (auto buf = yawn::vst3::ARAHost::readRawClipFile(rawPath, fileSr)) {
                yawn::vst3::ARAClipDescriptor desc;
                desc.persistentID = idBuf;
                desc.name = idBuf;
                desc.buffer = std::move(buf);
                desc.sourceSampleRate = fileSr;
                desc.startInPlaybackSec = startSec;
                desc.durationInPlaybackSec = durSec;
                desc.startInSourceSec = srcStartSec;
                g_pendingAraClips.push_back(std::move(desc));
            }
        }
#endif
    } else if (line.rfind("ARASYNC ", 0) == 0) {
#ifdef YAWN_HAS_ARA
        double bpm = 120.0;
        std::sscanf(line.c_str() + 8, "%lf", &bpm);
        if (g_araHost && g_araHost->isBound()) {
            g_araHost->syncClips(g_pendingAraClips, bpm);
        }
        g_pendingAraClips.clear();
#endif
    } else if (line.rfind("ARASTATEFILE ", 0) == 0) {
#ifdef YAWN_HAS_ARA
        std::vector<uint8_t> data;
        if (readStateFile(line.substr(13), data) && g_araHost && g_araHost->isBound()) {
            g_lastSentAraState = data;
            g_araHost->restoreArchive(data);
        }
#endif
    } else if (line.rfind("ARASTATE ", 0) == 0) {
#ifdef YAWN_HAS_ARA
        std::vector<uint8_t> data;
        if (decodeHex(line.substr(9), data) && g_araHost && g_araHost->isBound()) {
            g_lastSentAraState = data;
            g_araHost->restoreArchive(data);
        }
#endif
    } else if (line.rfind("STATEFILE ", 0) == 0) {
        std::vector<uint8_t> data;
        if (readStateFile(line.substr(10), data)) {
            std::fprintf(stderr, "[yawn_vst3_host] applying initial processor state from file (%zu bytes)\n",
                         data.size());
            applyProcessorState(data);
        }
    } else if (line.rfind("STATE ", 0) == 0) {
        std::vector<uint8_t> data;
        if (decodeHex(line.substr(6), data)) {
            std::fprintf(stderr, "[yawn_vst3_host] applying initial processor state (%zu bytes)\n",
                         data.size());
            applyProcessorState(data);
        }
    } else if (line.rfind("CSTATE ", 0) == 0) {
        std::vector<uint8_t> data;
        if (decodeHex(line.substr(7), data)) {
            std::fprintf(stderr, "[yawn_vst3_host] applying initial controller state (%zu bytes)\n",
                         data.size());
            applyControllerState(data);
        }
    } else if (line == "CLOSE") {
        g_quit = true;
    }
}

static void readStdinAndDispatch() {
    char buf[4096];
    while (true) {
        ssize_t n = ::read(g_stdinFd, buf, sizeof(buf));
        if (n > 0) { g_stdinBuf.append(buf, n); continue; }
        if (n == 0) { g_quit = true; return; }
        if (errno == EINTR) continue;
        break;  // EAGAIN
    }
    size_t pos;
    while ((pos = g_stdinBuf.find('\n')) != std::string::npos) {
        std::string line = g_stdinBuf.substr(0, pos);
        g_stdinBuf.erase(0, pos + 1);
        handleStdinLine(line);
    }
}

static void handleXEvent(XEvent& e) {
    switch (e.type) {
        case ClientMessage:
            if (static_cast<Atom>(e.xclient.data.l[0]) == g_wmDeleteAtom)
                g_quit = true;
            break;
        case ReparentNotify:
            std::fprintf(stderr, "[yawn_vst3_host] ReparentNotify: window 0x%lx reparented to 0x%lx\n",
                         (unsigned long)e.xreparent.window, (unsigned long)e.xreparent.parent);
            break;
        case MapNotify:
            std::fprintf(stderr, "[yawn_vst3_host] MapNotify: 0x%lx\n",
                         (unsigned long)e.xmap.window);
            break;
        case UnmapNotify:
            std::fprintf(stderr, "[yawn_vst3_host] UnmapNotify: 0x%lx\n",
                         (unsigned long)e.xunmap.window);
            break;
        case CreateNotify:
            std::fprintf(stderr, "[yawn_vst3_host] CreateNotify: 0x%lx (%dx%d)\n",
                         (unsigned long)e.xcreatewindow.window,
                         e.xcreatewindow.width, e.xcreatewindow.height);
            break;
        case ConfigureNotify:
            if (e.xconfigure.window == g_window)
                std::fprintf(stderr, "[yawn_vst3_host] ConfigureNotify parent: %dx%d\n",
                             e.xconfigure.width, e.xconfigure.height);
            break;
        default: break;
    }
}

int main(int argc, char* argv[]) {
    // Unbuffered stderr so diagnostics survive even on abrupt exit.
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    // Scan mode: enumerate a module's plugins as JSON and exit —
    // see runScanMode above. Checked before the editor usage gate.
    if (argc == 3 && std::strcmp(argv[1], "--scan") == 0)
        return runScanMode(argv[2]);

    std::fprintf(stderr, "[yawn_vst3_host] starting, argc=%d\n", argc);

    if (argc < 4) {
        std::fprintf(stderr, "Usage: yawn_vst3_host <vst3_path> <class_id> <window_title>\n"
                             "       yawn_vst3_host --scan <vst3_path>\n");
        return 1;
    }
    std::string vst3Path    = argv[1];
    std::string classIdHex  = argv[2];
    std::string windowTitle = argv[3];

    std::fprintf(stderr, "[yawn_vst3_host] path=%s classID=%s\n",
                 vst3Path.c_str(), classIdHex.c_str());

    int flags = ::fcntl(g_stdinFd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(g_stdinFd, F_SETFL, flags | O_NONBLOCK);

    ::signal(SIGPIPE, SIG_IGN);

    if (!XInitThreads()) {
        std::fprintf(stderr, "XInitThreads failed\n");
    }

    g_display = XOpenDisplay(nullptr);
    if (!g_display) {
        const char* d = std::getenv("DISPLAY");
        std::fprintf(stderr, "Failed to open X display (DISPLAY=%s)\n", d ? d : "");
        return 1;
    }

    // Install a non-fatal X11 error handler: JUCE-based VST3 plugins can emit
    // harmless BadAtom/BadWindow requests under Xvfb or minimal WMs, which
    // otherwise trigger Xlib's default exit(1) handler.
    XSetErrorHandler([](Display* dpy, XErrorEvent* ev) -> int {
        char errText[128] = {};
        XGetErrorText(dpy, ev->error_code, errText, sizeof(errText));
        std::fprintf(stderr, "[yawn_vst3_host] Non-fatal X11 error: %s (opcode=%d.%d)\n",
                     errText, ev->request_code, ev->minor_code);
        return 0;
    });

    std::string error;
    auto module = VST3::Hosting::Module::create(vst3Path, error);
    if (!module) {
        std::fprintf(stderr, "Failed to load '%s': %s\n", vst3Path.c_str(), error.c_str());
        XCloseDisplay(g_display);
        return 1;
    }

    auto optUid = VST3::UID::fromString(classIdHex, false);
    if (!optUid) {
        std::fprintf(stderr, "Invalid class ID: %s\n", classIdHex.c_str());
        XCloseDisplay(g_display);
        return 1;
    }
    auto uid = *optUid;

    auto& factory = module->getFactory();
    auto component = factory.createInstance<Vst::IComponent>(uid);
    if (!component) {
        std::fprintf(stderr, "Failed to create component\n");
        XCloseDisplay(g_display);
        return 1;
    }
    component->initialize(&g_hostApp);
    g_component = component;

#ifdef YAWN_HAS_ARA
    g_araHost = yawn::vst3::ARAHost::tryBind(module, component.get());
    if (g_araHost) {
        yawn::vst3::ARAPlaybackCallbacks cbs;
        cbs.onStartPlayback = []() {
            sendState();
            writePipe("ARAPLAY\n", 8);
        };
        cbs.onStopPlayback = []() {
            writePipe("ARASTOP\n", 8);
        };
        cbs.onSetPlaybackPosition = [](double sec) {
            char buf[64];
            int len = std::snprintf(buf, sizeof(buf), "ARASEEK %.9f\n", sec);
            if (len > 0) writePipe(buf, len);
        };
        g_araHost->setPlaybackCallbacks(std::move(cbs));
    }
#endif

    bool controllerIsComponent = false;
    if (component->queryInterface(Vst::IEditController::iid,
                                   reinterpret_cast<void**>(&g_controller)) == kResultOk) {
        controllerIsComponent = true;
    } else {
        TUID controllerCID;
        if (component->getControllerClassId(controllerCID) == kResultOk) {
            g_controller = factory.createInstance<Vst::IEditController>(
                VST3::UID::fromTUID(controllerCID));
            if (g_controller) g_controller->initialize(&g_hostApp);
        }
    }
    if (!g_controller) {
        std::fprintf(stderr, "Failed to get controller\n");
        component->terminate();
        g_component = nullptr;
        component = nullptr;
        XCloseDisplay(g_display);
        return 1;
    }

    // Connect component and controller via IConnectionPoint if present.
    // Required by some plugins (incl. JUCE-based ones like Surge XT) before
    // createView will succeed.
    IPtr<Vst::ConnectionProxy> compProxy, ctrlProxy;
    FUnknownPtr<Vst::IConnectionPoint> compCP, ctrlCP;
    if (!controllerIsComponent) {
        compCP = g_component;
        ctrlCP = g_controller;
        if (compCP && ctrlCP) {
            compProxy = owned(new Vst::ConnectionProxy(compCP));
            ctrlProxy = owned(new Vst::ConnectionProxy(ctrlCP));
            compProxy->connect(ctrlCP);
            ctrlProxy->connect(compCP);
        }
    }
    auto disconnectPoints = [&]() {
        if (compProxy && ctrlCP) compProxy->disconnect(ctrlCP);
        if (ctrlProxy && compCP) ctrlProxy->disconnect(compCP);
        compProxy = nullptr;
        ctrlProxy = nullptr;
        compCP = nullptr;
        ctrlCP = nullptr;
    };

    // Transfer the component's state to the controller so parameter defaults line up.
    if (!controllerIsComponent) {
        MemoryStream stateStream;
        if (g_component->getState(&stateStream) == kResultOk) {
            int64 zero = 0;
            stateStream.seek(0, IBStream::kIBSeekSet, &zero);
            g_controller->setComponentState(&stateStream);
        }
    }

    g_controller->setComponentHandler(&g_componentHandler);

    std::fprintf(stderr, "[yawn_vst3_host] creating editor view\n");
    auto* rawView = g_controller->createView(Vst::ViewType::kEditor);
    if (!rawView) {
        std::fprintf(stderr, "[yawn_vst3_host] createView returned null\n");
        g_controller->setComponentHandler(nullptr);
        if (!controllerIsComponent) g_controller->terminate();
        component->terminate();
        g_controller = nullptr;
        g_component = nullptr;
        component = nullptr;
        XCloseDisplay(g_display);
        return 1;
    }
    auto plugView = owned(rawView);
    std::fprintf(stderr, "[yawn_vst3_host] view created\n");

    if (plugView->isPlatformTypeSupported(kPlatformTypeX11EmbedWindowID) != kResultOk) {
        std::fprintf(stderr, "Plugin does not support X11EmbedWindowID\n");
        plugView = nullptr;
        g_controller->setComponentHandler(nullptr);
        if (!controllerIsComponent) g_controller->terminate();
        component->terminate();
        g_controller = nullptr;
        g_component = nullptr;
        component = nullptr;
        XCloseDisplay(g_display);
        return 1;
    }

    ViewRect viewRect = {};
    if (plugView->getSize(&viewRect) != kResultOk) {
        viewRect.right = 800; viewRect.bottom = 600;
    }
    int w = viewRect.getWidth();
    int h = viewRect.getHeight();
    if (w <= 0) w = 800;
    if (h <= 0) h = 600;

    int screen = DefaultScreen(g_display);
    g_window = XCreateSimpleWindow(
        g_display, RootWindow(g_display, screen),
        0, 0, static_cast<unsigned>(w), static_cast<unsigned>(h), 0,
        BlackPixel(g_display, screen), BlackPixel(g_display, screen));

    XStoreName(g_display, g_window, windowTitle.c_str());
    g_wmDeleteAtom = XInternAtom(g_display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(g_display, g_window, &g_wmDeleteAtom, 1);
    XSelectInput(g_display, g_window,
                 ExposureMask | StructureNotifyMask | SubstructureNotifyMask);
    XMapWindow(g_display, g_window);
    XSync(g_display, False);  // ensure window is realized before plugin reparents into it

    std::fprintf(stderr, "[yawn_vst3_host] created X window id=0x%lx (%dx%d)\n",
                 (unsigned long)g_window, w, h);

    g_plugFrame = owned(new XPlugFrame(g_display, g_window));
    plugView->setFrame(g_plugFrame.get());

    std::fprintf(stderr, "[yawn_vst3_host] calling attached(X11EmbedWindowID)\n");
    auto attachResult = plugView->attached(
        reinterpret_cast<void*>(static_cast<uintptr_t>(g_window)),
        kPlatformTypeX11EmbedWindowID);
    std::fprintf(stderr, "[yawn_vst3_host] attached returned %d\n", (int)attachResult);
    if (attachResult != kResultOk) {
        std::fprintf(stderr, "Failed to attach view (result=%d)\n", static_cast<int>(attachResult));
        plugView->setFrame(nullptr);
        plugView = nullptr;
        g_plugFrame = nullptr;
        XDestroyWindow(g_display, g_window);
        g_controller->setComponentHandler(nullptr);
        if (!controllerIsComponent) g_controller->terminate();
        component->terminate();
        g_controller = nullptr;
        g_component = nullptr;
        component = nullptr;
        XCloseDisplay(g_display);
        return 1;
    }

    // Log child windows of our parent to see what the plugin placed inside
    {
        ::Window rootRet, parentRet;
        ::Window* children = nullptr;
        unsigned int nChildren = 0;
        if (XQueryTree(g_display, g_window, &rootRet, &parentRet, &children, &nChildren)) {
            std::fprintf(stderr, "[yawn_vst3_host] parent has %u children after attach\n", nChildren);
            for (unsigned int i = 0; i < nChildren; ++i) {
                XWindowAttributes attr = {};
                XGetWindowAttributes(g_display, children[i], &attr);
                std::fprintf(stderr, "[yawn_vst3_host]   child[%u]=0x%lx %dx%d map=%d\n",
                             i, (unsigned long)children[i], attr.width, attr.height,
                             attr.map_state);
                if (attr.map_state != IsViewable) {
                    std::fprintf(stderr, "[yawn_vst3_host]   mapping child[%u]\n", i);
                    XMapWindow(g_display, children[i]);
                }
            }
            if (children) XFree(children);
            XFlush(g_display);
        }
    }

    writePipe("READY\n", 6);

    int xfd = ConnectionNumber(g_display);

    // ── Main loop: poll X11, stdin, and plugin-registered FDs; fire timers ──
    while (!g_quit) {
        while (XPending(g_display)) {
            XEvent e;
            XNextEvent(g_display, &e);
            handleXEvent(e);
        }

        int64_t now = RunLoopImpl::nowMs();
        static int64_t lastStatePollMs = 0;
        if (now - lastStatePollMs >= 500) {
            lastStatePollMs = now;
            sendState();
        }
        int64_t nextDeadline = now + 50;  // 50 ms ceiling so we re-poll regularly
        for (auto& t : g_runLoop.m_timers) {
            if (t.nextFireMs < nextDeadline) nextDeadline = t.nextFireMs;
        }
        int timeoutMs = static_cast<int>(std::max<int64_t>(0, nextDeadline - now));

        auto handlersSnapshot = g_runLoop.m_eventHandlers;

        std::vector<pollfd> fds;
        fds.reserve(2 + handlersSnapshot.size());
        fds.push_back({xfd,       POLLIN, 0});
        fds.push_back({g_stdinFd, POLLIN, 0});
        for (auto& eh : handlersSnapshot) fds.push_back({eh.fd, POLLIN, 0});

        int n = ::poll(fds.data(), fds.size(), timeoutMs);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (fds[0].revents & POLLIN) {
            while (XPending(g_display)) {
                XEvent e;
                XNextEvent(g_display, &e);
                handleXEvent(e);
            }
        }

        if (fds[1].revents & POLLIN) {
            readStdinAndDispatch();
        } else if (fds[1].revents & (POLLHUP | POLLERR)) {
            g_quit = true;
        }

        for (size_t i = 0; i < handlersSnapshot.size(); ++i) {
            if (!(fds[i + 2].revents & POLLIN)) continue;
            auto& snap = handlersSnapshot[i];
            bool stillReg = false;
            for (auto& cur : g_runLoop.m_eventHandlers) {
                if (cur.handler == snap.handler && cur.fd == snap.fd) { stillReg = true; break; }
            }
            if (stillReg) {
                static int nFires = 0;
                if (++nFires <= 10)
                    std::fprintf(stderr, "[yawn_vst3_host] firing onFDIsSet fd=%d (#%d)\n",
                                 (int)snap.fd, nFires);
                snap.handler->onFDIsSet(snap.fd);
            }
        }

        now = RunLoopImpl::nowMs();
        std::vector<RunLoopImpl::Timer> due;
        for (auto& t : g_runLoop.m_timers) {
            if (t.nextFireMs <= now) {
                due.push_back(t);
                t.nextFireMs = now + static_cast<int64_t>(t.intervalMs);
            }
        }
        for (auto& t : due) {
            bool stillReg = false;
            for (auto& cur : g_runLoop.m_timers) {
                if (cur.handler == t.handler) { stillReg = true; break; }
            }
            if (stillReg) t.handler->onTimer();
        }

#ifdef YAWN_HAS_ARA
        static int64_t lastAraPollMs = 0;
        if (g_araHost && g_araHost->isBound() && now - lastAraPollMs >= 250) {
            lastAraPollMs = now;
            sendState();
        }
#endif
    }

    // Flush final state before closing
    sendState();

    // ── Cleanup ──
    if (plugView) {
        plugView->removed();
        plugView->setFrame(nullptr);
        plugView = nullptr;
    }
    g_plugFrame = nullptr;

    if (g_window) {
        XDestroyWindow(g_display, g_window);
        g_window = 0;
    }

    g_controller->setComponentHandler(nullptr);
    disconnectPoints();
#ifdef YAWN_HAS_ARA
    g_araHost.reset();
#endif
    if (!controllerIsComponent) g_controller->terminate();
    component->terminate();
    g_controller = nullptr;
    g_component = nullptr;
    component = nullptr;
    module = nullptr;

    XCloseDisplay(g_display);
    g_display = nullptr;

    return 0;
}

#else
// Other platforms stub
#include <cstdio>
int main() {
    fprintf(stderr, "VST3 editor host not supported on this platform yet\n");
    return 1;
}
#endif
