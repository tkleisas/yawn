#ifdef YAWN_HAS_VST3

#include "vst3/VST3EditorWindow.h"
#include "vst3/VST3Host.h"
#include "util/Logger.h"

#include <cstdio>
#include <filesystem>
#include <fstream>

#ifdef _WIN32
#include <shlwapi.h>
#pragma comment(lib, "shlwapi.lib")
#elif defined(__linux__)
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <cerrno>
#include <cstring>
#include <climits>
#include <vector>
#endif

namespace yawn {
namespace vst3 {

VST3EditorWindow::~VST3EditorWindow() {
    close();
}

#ifdef _WIN32

bool VST3EditorWindow::open(VST3PluginInstance* instance,
                             const std::string& modulePath,
                             const std::string& classID,
                             const std::string& title)
{
    if (isOpen()) close();
    if (!instance) return false;

    m_instance = instance;
    m_initialStateSent = false;

    // ── Create anonymous pipes for bidirectional IPC ──
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE hChildStdinRd = INVALID_HANDLE_VALUE;
    HANDLE hChildStdoutWr = INVALID_HANDLE_VALUE;

    if (!CreatePipe(&hChildStdinRd, &m_pipeWrite, &sa, 0) ||
        !CreatePipe(&m_pipeRead, &hChildStdoutWr, &sa, 0)) {
        LOG_ERROR("VST3", "Failed to create pipes for editor process");
        m_instance = nullptr;
        return false;
    }

    // Parent's ends must NOT be inheritable
    SetHandleInformation(m_pipeWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(m_pipeRead, HANDLE_FLAG_INHERIT, 0);

    // ── Find yawn_vst3_host.exe next to YAWN.exe ──
    wchar_t exeDir[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
    PathRemoveFileSpecW(exeDir);

    std::wstring hostExe(exeDir);
    hostExe += L"\\yawn_vst3_host.exe";

    // Build command line
    int utf8Len = WideCharToMultiByte(CP_UTF8, 0, hostExe.c_str(), -1,
                                       nullptr, 0, nullptr, nullptr);
    std::string hostExeUtf8(utf8Len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, hostExe.c_str(), -1,
                         &hostExeUtf8[0], utf8Len, nullptr, nullptr);
    if (!hostExeUtf8.empty() && hostExeUtf8.back() == '\0')
        hostExeUtf8.pop_back();

    std::string cmdLine = "\"" + hostExeUtf8 + "\" "
                        + "\"" + modulePath + "\" "
                        + "\"" + classID + "\" "
                        + "\"" + title + "\"";

    int wLen = MultiByteToWideChar(CP_UTF8, 0, cmdLine.c_str(), -1, nullptr, 0);
    std::wstring wCmdLine(wLen, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, cmdLine.c_str(), -1, &wCmdLine[0], wLen);

    // ── Launch child with redirected stdin/stdout ──
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hChildStdinRd;
    si.hStdOutput = hChildStdoutWr;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);

    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(
        hostExe.c_str(), &wCmdLine[0],
        nullptr, nullptr, TRUE,  // bInheritHandles = TRUE
        0, nullptr, nullptr,
        &si, &pi);

    // Close child-side pipe handles in parent (child inherited them)
    CloseHandle(hChildStdinRd);
    CloseHandle(hChildStdoutWr);

    if (!ok) {
        LOG_ERROR("VST3", "Failed to launch editor process for '%s' (error=%lu)",
                  title.c_str(), GetLastError());
        CloseHandle(m_pipeRead);  m_pipeRead = INVALID_HANDLE_VALUE;
        CloseHandle(m_pipeWrite); m_pipeWrite = INVALID_HANDLE_VALUE;
        m_instance = nullptr;
        return false;
    }

    m_process = pi.hProcess;
    m_processThread = pi.hThread;

    LOG_INFO("VST3", "Editor process launched for '%s' (PID=%lu)",
             title.c_str(), pi.dwProcessId);
    return true;
}

void VST3EditorWindow::close() {
    // Send CLOSE command if pipe is still open
    if (m_pipeWrite != INVALID_HANDLE_VALUE) {
        const char cmd[] = "CLOSE\n";
        DWORD written;
        WriteFile(m_pipeWrite, cmd, sizeof(cmd) - 1, &written, nullptr);
    }

    if (m_process) {
        // Wait up to 3 seconds for graceful exit
        if (WaitForSingleObject(m_process, 3000) == WAIT_TIMEOUT) {
            TerminateProcess(m_process, 0);
            WaitForSingleObject(m_process, 1000);
        }
        CloseHandle(m_process);
        m_process = nullptr;
    }
    if (m_processThread) {
        CloseHandle(m_processThread);
        m_processThread = nullptr;
    }
    if (m_pipeRead != INVALID_HANDLE_VALUE) {
        CloseHandle(m_pipeRead);
        m_pipeRead = INVALID_HANDLE_VALUE;
    }
    if (m_pipeWrite != INVALID_HANDLE_VALUE) {
        CloseHandle(m_pipeWrite);
        m_pipeWrite = INVALID_HANDLE_VALUE;
    }
    m_readBuffer.clear();
    m_initialStateSent = false;
    for (const auto& f : m_tempAraFiles) {
        std::error_code ec;
        std::filesystem::remove(f, ec);
    }
    m_tempAraFiles.clear();
    m_instance = nullptr;
}

bool VST3EditorWindow::isOpen() const {
    if (!m_process) return false;
    return WaitForSingleObject(m_process, 0) == WAIT_TIMEOUT;
}

void VST3EditorWindow::pollParamChanges() {
    if (m_pipeRead == INVALID_HANDLE_VALUE) return;

    DWORD available = 0;
    if (!PeekNamedPipe(m_pipeRead, nullptr, 0, nullptr, &available, nullptr) || available == 0)
        return;

    char buf[4096];
    DWORD toRead = (available < sizeof(buf) - 1) ? available : sizeof(buf) - 1;
    DWORD bytesRead = 0;
    if (!ReadFile(m_pipeRead, buf, toRead, &bytesRead, nullptr) || bytesRead == 0)
        return;

    m_readBuffer.append(buf, bytesRead);

    // Process complete lines
    size_t pos;
    while ((pos = m_readBuffer.find('\n')) != std::string::npos) {
        std::string line = m_readBuffer.substr(0, pos);
        m_readBuffer.erase(0, pos + 1);
        processLine(line);
    }
}

void VST3EditorWindow::sendParamChange(unsigned int paramId, double value) {
    if (m_pipeWrite == INVALID_HANDLE_VALUE) return;
    char buf[128];
    int len = snprintf(buf, sizeof(buf), "PARAM %u %.15g\n", paramId, value);
    DWORD written;
    WriteFile(m_pipeWrite, buf, static_cast<DWORD>(len), &written, nullptr);
}

#elif defined(__linux__)

namespace {
bool waitChildExit(pid_t pid, int timeoutMs) {
    int waited = 0;
    while (waited < timeoutMs) {
        int status = 0;
        pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid || r < 0) return true;
        ::usleep(50 * 1000);
        waited += 50;
    }
    return false;
}
} // namespace

bool VST3EditorWindow::open(VST3PluginInstance* instance,
                             const std::string& modulePath,
                             const std::string& classID,
                             const std::string& title)
{
    if (isOpen()) close();
    if (!instance) return false;

    // Ignore SIGPIPE process-wide — otherwise writes to a pipe whose child
    // already exited (editor window closed by user) would terminate YAWN.
    static const bool _ignore_sigpipe = []() {
        struct sigaction sa = {};
        sa.sa_handler = SIG_IGN;
        sigaction(SIGPIPE, &sa, nullptr);
        return true;
    }();
    (void)_ignore_sigpipe;

    m_instance = instance;
    m_initialStateSent = false;

    int childIn[2]  = {-1, -1};  // parent writes childIn[1] -> child stdin childIn[0]
    int childOut[2] = {-1, -1};  // child writes childOut[1] -> parent reads childOut[0]
    if (::pipe(childIn) < 0) {
        LOG_ERROR("VST3", "pipe() failed: %s", std::strerror(errno));
        m_instance = nullptr;
        return false;
    }
    if (::pipe(childOut) < 0) {
        LOG_ERROR("VST3", "pipe() failed: %s", std::strerror(errno));
        ::close(childIn[0]); ::close(childIn[1]);
        m_instance = nullptr;
        return false;
    }

    // Locate yawn_vst3_host next to the running YAWN executable
    char buf[PATH_MAX] = {};
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    std::string hostExe;
    if (n > 0) {
        std::string exePath(buf, n);
        auto slash = exePath.find_last_of('/');
        hostExe = (slash == std::string::npos)
            ? std::string("./yawn_vst3_host")
            : exePath.substr(0, slash + 1) + "yawn_vst3_host";
    } else {
        hostExe = "yawn_vst3_host";
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        LOG_ERROR("VST3", "fork() failed: %s", std::strerror(errno));
        ::close(childIn[0]);  ::close(childIn[1]);
        ::close(childOut[0]); ::close(childOut[1]);
        m_instance = nullptr;
        return false;
    }

    if (pid == 0) {
        // Child: rewire stdio to pipes, exec the host
        ::dup2(childIn[0],  STDIN_FILENO);
        ::dup2(childOut[1], STDOUT_FILENO);
        ::close(childIn[0]);  ::close(childIn[1]);
        ::close(childOut[0]); ::close(childOut[1]);

        std::vector<char*> argv = {
            const_cast<char*>(hostExe.c_str()),
            const_cast<char*>(modulePath.c_str()),
            const_cast<char*>(classID.c_str()),
            const_cast<char*>(title.c_str()),
            nullptr
        };
        ::execvp(argv[0], argv.data());
        std::fprintf(stderr, "execvp '%s' failed: %s\n",
                     hostExe.c_str(), std::strerror(errno));
        _exit(127);
    }

    // Parent
    ::close(childIn[0]);
    ::close(childOut[1]);
    m_pid       = pid;
    m_pipeWrite = childIn[1];
    m_pipeRead  = childOut[0];

    int flags = ::fcntl(m_pipeRead, F_GETFL, 0);
    if (flags >= 0) ::fcntl(m_pipeRead, F_SETFL, flags | O_NONBLOCK);

    LOG_INFO("VST3", "Editor process launched for '%s' (PID=%d)",
             title.c_str(), (int)pid);
    return true;
}

void VST3EditorWindow::close() {
    // Only send CLOSE if the child is still alive; otherwise the write EPIPEs.
    if (m_pipeWrite >= 0 && isOpen()) {
        const char cmd[] = "CLOSE\n";
        ssize_t r = ::write(m_pipeWrite, cmd, sizeof(cmd) - 1);
        (void)r;
    }
    if (m_pid > 0) {
        if (!waitChildExit(m_pid, 3000)) {
            ::kill(m_pid, SIGTERM);
            if (!waitChildExit(m_pid, 1000)) {
                ::kill(m_pid, SIGKILL);
                int status = 0;
                ::waitpid(m_pid, &status, 0);
            }
        }
        m_pid = 0;
    }
    if (m_pipeRead  >= 0) { ::close(m_pipeRead);  m_pipeRead  = -1; }
    if (m_pipeWrite >= 0) { ::close(m_pipeWrite); m_pipeWrite = -1; }
    m_readBuffer.clear();
    m_initialStateSent = false;
    for (const auto& f : m_tempAraFiles) {
        std::error_code ec;
        std::filesystem::remove(f, ec);
    }
    m_tempAraFiles.clear();
    m_instance = nullptr;
}

bool VST3EditorWindow::isOpen() const {
    if (m_pid <= 0) return false;
    int status = 0;
    pid_t r = ::waitpid(m_pid, &status, WNOHANG);
    if (r == m_pid || r < 0) {
        m_pid = 0;
        return false;
    }
    return true;
}

void VST3EditorWindow::pollParamChanges() {
    if (m_pipeRead < 0) return;

    char buf[4096];
    while (true) {
        ssize_t n = ::read(m_pipeRead, buf, sizeof(buf));
        if (n > 0) {
            m_readBuffer.append(buf, n);
            continue;
        }
        if (n == 0) break;  // EOF (child closed stdout)
        if (errno == EINTR) continue;
        break;  // EAGAIN/EWOULDBLOCK
    }

    size_t pos;
    while ((pos = m_readBuffer.find('\n')) != std::string::npos) {
        std::string line = m_readBuffer.substr(0, pos);
        m_readBuffer.erase(0, pos + 1);
        processLine(line);
    }
}

void VST3EditorWindow::sendParamChange(unsigned int paramId, double value) {
    if (m_pipeWrite < 0) return;
    char buf[128];
    int len = std::snprintf(buf, sizeof(buf), "PARAM %u %.15g\n", paramId, value);
    if (len > 0) {
        ssize_t r = ::write(m_pipeWrite, buf, len);
        (void)r;
    }
}

#else

bool VST3EditorWindow::open(VST3PluginInstance*, const std::string&,
                             const std::string&, const std::string&)
{
    LOG_WARN("VST3", "Plugin editor not yet supported on this platform");
    return false;
}

void VST3EditorWindow::close() {}
bool VST3EditorWindow::isOpen() const { return false; }
void VST3EditorWindow::pollParamChanges() {}
void VST3EditorWindow::sendParamChange(unsigned int, double) {}

#endif // _WIN32 / __linux__

// ── Platform-agnostic line parser ──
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

void VST3EditorWindow::sendInitialState() {
    if (!m_instance) return;

    auto sendRaw = [this](const std::string& msg) {
        if (msg.empty()) return;
#ifdef _WIN32
        if (m_pipeWrite == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        WriteFile(m_pipeWrite, msg.data(), (DWORD)msg.size(), &written, nullptr);
#else
        if (m_pipeWrite < 0) return;
        size_t off = 0;
        while (off < msg.size()) {
            ssize_t n = ::write(m_pipeWrite, msg.data() + off, msg.size() - off);
            if (n <= 0) break;
            off += (size_t)n;
        }
#endif
    };

    auto sendBlob = [&](const char* inlineTag, const char* fileTag, const std::vector<uint8_t>& blob) {
        if (blob.empty()) return;
        if (blob.size() > 16384) {
            auto tmpPath = std::filesystem::temp_directory_path() /
                           ("yawn_vst3_init_" + std::string(fileTag) + "_" +
                            std::to_string(reinterpret_cast<uintptr_t>(this)) + ".bin");
            std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
            if (ofs) {
                ofs.write(reinterpret_cast<const char*>(blob.data()),
                          static_cast<std::streamsize>(blob.size()));
                if (ofs.good()) {
                    m_tempAraFiles.push_back(tmpPath.string());
                    sendRaw(std::string(fileTag) + " " + tmpPath.string() + "\n");
                    return;
                }
            }
        }
        sendRaw(std::string(inlineTag) + " " + toHex(blob) + "\n");
    };

    std::vector<uint8_t> processorState;
    if (m_instance->getProcessorState(processorState) && !processorState.empty()) {
        LOG_INFO("VST3", "Sending initial processor state (%zu bytes)", processorState.size());
        sendBlob("STATE", "STATEFILE", processorState);
    }
    std::vector<uint8_t> controllerState;
    if (m_instance->getControllerState(controllerState) && !controllerState.empty()) {
        LOG_INFO("VST3", "Sending initial controller state (%zu bytes)", controllerState.size());
        sendRaw("CSTATE " + toHex(controllerState) + "\n");
    }

#ifdef YAWN_HAS_ARA
    if (m_instance->isARABound()) {
        auto* ara = m_instance->araHost();
        const auto& clips = ara->syncedClips();
        if (!clips.empty()) {
            auto tmpDir = std::filesystem::temp_directory_path();
            for (size_t i = 0; i < clips.size(); ++i) {
                const auto& c = clips[i];
                if (!c.buffer) continue;
                std::string rawPath = (tmpDir / ("yawn_ara_" + std::to_string(reinterpret_cast<uintptr_t>(this)) +
                                                 "_" + std::to_string(i) + ".yara")).string();
                if (ARAHost::writeRawClipFile(*c.buffer, c.sourceSampleRate, rawPath)) {
                    m_tempAraFiles.push_back(rawPath);
                    char hdr[512];
                    std::snprintf(hdr, sizeof(hdr), "ARACLIP %s %.6f %.6f %.6f %.6f %s\n",
                                  c.persistentID.empty() ? ("clip_" + std::to_string(i)).c_str() : c.persistentID.c_str(),
                                  c.sourceSampleRate, c.startInPlaybackSec,
                                  c.durationInPlaybackSec, c.startInSourceSec, rawPath.c_str());
                    sendRaw(hdr);
                }
            }
            char syncCmd[64];
            std::snprintf(syncCmd, sizeof(syncCmd), "ARASYNC %.6f\n", ara->syncedBpm());
            sendRaw(syncCmd);
        }
        std::vector<uint8_t> araArchive;
        if (ara->storeArchive(araArchive) && !araArchive.empty()) {
            LOG_INFO("ARA", "Sending initial ARA2 archive (%zu bytes) to editor", araArchive.size());
            sendBlob("ARASTATE", "ARASTATEFILE", araArchive);
        }
    }
#endif

    m_initialStateSent = true;
}

static bool readAndRemoveTempFile(const std::string& path, std::vector<uint8_t>& out) {
    out.clear();
    if (path.empty()) return false;
    {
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
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return !out.empty();
}

void VST3EditorWindow::processLine(const std::string& line) {
    if (line.size() > 6 && line[0] == 'P' && line[1] == 'A') {
        // "PARAM <id> <value>"
        unsigned rawId = 0;
        double value = 0.0;
        if (sscanf(line.c_str() + 6, "%u %lf", &rawId, &value) == 2) {
            if (m_instance) {
                m_instance->setParameterNormalized(
                    static_cast<Steinberg::Vst::ParamID>(rawId), value);
            }
        }
    } else if (line.rfind("ARASTATEFILE ", 0) == 0) {
#ifdef YAWN_HAS_ARA
        std::vector<uint8_t> data;
        if (readAndRemoveTempFile(line.substr(13), data) &&
            m_instance && m_instance->isARABound()) {
            LOG_INFO("ARA", "Applying ARA2 archive from file (%zu bytes)", data.size());
            m_instance->araHost()->restoreArchive(data);
        }
#endif
    } else if (line.rfind("ARASTATE ", 0) == 0) {
#ifdef YAWN_HAS_ARA
        std::string hex = line.substr(9);
        std::vector<uint8_t> data;
        data.reserve(hex.size() / 2);
        for (size_t i = 0; i + 1 < hex.size(); i += 2) {
            unsigned byte = 0;
            if (std::sscanf(hex.c_str() + i, "%2x", &byte) == 1)
                data.push_back(static_cast<uint8_t>(byte));
        }
        if (m_instance && m_instance->isARABound() && !data.empty()) {
            m_instance->araHost()->restoreArchive(data);
        }
#endif
    } else if (line.rfind("STATEFILE ", 0) == 0) {
        std::vector<uint8_t> data;
        if (readAndRemoveTempFile(line.substr(10), data) && m_instance) {
            LOG_INFO("VST3", "Applying processor state from file (%zu bytes)", data.size());
            m_instance->setProcessorState(data);
        }
    } else if (line.size() > 6 && line[0] == 'S' && line[1] == 'T') {
        // "STATE <hex>"
        std::string hex = line.substr(6);
        std::vector<uint8_t> data;
        data.reserve(hex.size() / 2);
        for (size_t i = 0; i + 1 < hex.size(); i += 2) {
            unsigned byte = 0;
            if (sscanf(hex.c_str() + i, "%2x", &byte) == 1) {
                data.push_back(static_cast<uint8_t>(byte));
            }
        }
        if (m_instance && !data.empty()) {
            LOG_INFO("VST3", "Applying preset state (%zu bytes)", data.size());
            m_instance->setProcessorState(data);
        }
    } else if (line == "ARAPLAY") {
        LOG_INFO("ARA", "Plugin requested host playback start");
        if (onTransportPlay) onTransportPlay();
    } else if (line == "ARASTOP") {
        LOG_INFO("ARA", "Plugin requested host playback stop");
        if (onTransportStop) onTransportStop();
    } else if (line.rfind("ARASEEK ", 0) == 0) {
        double sec = 0.0;
        if (std::sscanf(line.c_str() + 8, "%lf", &sec) == 1 && onTransportSeek) {
            onTransportSeek(sec);
        }
    } else if (line == "READY") {
        LOG_INFO("VST3", "Editor process ready");
        if (!m_initialStateSent)
            sendInitialState();
    }
}

} // namespace vst3
} // namespace yawn

#endif // YAWN_HAS_VST3
