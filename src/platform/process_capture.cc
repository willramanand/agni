#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "platform/process_tuning.h"
#include "platform/subprocess.h"
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>     // IWYU pragma: keep
#include <share.h>  // IWYU pragma: keep
#include <sys/stat.h>

#include <bit>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#else
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifndef _WIN32
extern char** environ;
#endif

namespace crux {
namespace {
using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
std::expected<File, std::string> Temporary() {
  FILE* file = nullptr;
#ifdef _WIN32
  if (::tmpfile_s(&file)) {
    return std::unexpected("cannot create a temporary tool-output stream");
  }
#else
  file = std::tmpfile();
#endif
  if (!file) {
    return std::unexpected("cannot create a temporary tool-output stream");
  }
#ifndef _WIN32
  const int fd = fileno(file);
  if (fd >= 0) {
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0) {
      (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
  }
#endif
  return File(file, &std::fclose);
}
// Windows: a watched capture is a named delete-on-close file, so the watch can
// open its own descriptor (its own read position) on it; a tmpfile stream
// cannot be reopened. POSIX: the watch reads the tmpfile with pread, so any
// capture works.
std::expected<File, std::string> WatchedTemporary(std::wstring& path) {
#ifdef _WIN32
  for (int attempt = 0; attempt < 16; ++attempt) {
    std::array<wchar_t, L_tmpnam_s> name{};
    if (_wtmpnam_s(name.data(), name.size())) {
      break;
    }
    int fd = -1;
    if (_wsopen_s(&fd, name.data(),
                  _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_TEMPORARY |
                      _O_NOINHERIT,
                  _SH_DENYNO, _S_IREAD | _S_IWRITE) != 0) {
      continue;  // the name was taken meanwhile
    }
    FILE* file = _fdopen(fd, "w+b");
    if (!file) {
      _close(fd);
      break;
    }
    path = name.data();
    return File(file, &std::fclose);
  }
  return std::unexpected("cannot create a temporary tool-output stream");
#else
  (void)path;
  return Temporary();
#endif
}
int Descriptor(FILE* file) {
#ifdef _WIN32
  return _fileno(file);
#else
  return fileno(file);
#endif
}
std::string TimeoutText(unsigned timeout_ms) {
  return timeout_ms >= 1000 && timeout_ms % 1000 == 0
             ? std::to_string(timeout_ms / 1000) + " s"
             : std::to_string(timeout_ms) + " ms";
}
std::expected<std::string, std::string> Contents(FILE* file, size_t limit,
                                                bool& truncated, bool tail) {
  bool skipped = false;
  if (tail) {
    // Start `limit` bytes before the end (the whole stream when it fits).
    if (std::fseek(file, 0, SEEK_END) != 0) {
      return std::unexpected("cannot seek captured tool output");
    }
    const long size = std::ftell(file);
    if (size < 0) {
      return std::unexpected("cannot size captured tool output");
    }
    const auto length = static_cast<size_t>(size);
    const size_t skip = length > limit ? length - limit : 0;
    skipped = skip > 0;
    truncated = truncated || skipped;
    // H1.6b: one byte before the cut too, so a cut exactly at a line start
    // keeps that line.
    if (std::fseek(file, static_cast<long>(skipped ? skip - 1 : 0), SEEK_SET) !=
        0) {
      return std::unexpected("cannot seek captured tool output");
    }
  } else if (std::fseek(file, 0, SEEK_SET) != 0) {
    return std::unexpected("cannot seek captured tool output");
  }
  std::array<char, 4096> buffer{};
  std::string result;
  const size_t read_limit = skipped ? limit + 1 : limit;
  while (!std::feof(file) && !std::ferror(file)) {
    const auto count = std::fread(buffer.data(), 1, buffer.size(), file);
    const auto available = read_limit - result.size();
    result.append(buffer.data(), std::min(count, available));
    if (count > available) {
      truncated = true;
      break;
    }
    if (count == 0) {
      break;
    }
  }
  if (std::ferror(file)) {
    return std::unexpected("cannot read captured tool output");
  }
  if (tail && skipped) {
    // The cut may land mid-line or mid UTF-8 sequence: start at the next line,
    // or, with no line break in the tail, at the next UTF-8 lead byte, so the
    // kept text stays valid. result[0] is the byte before the cut (not part of
    // the kept tail).
    const auto line = result.find('\n');
    size_t start = line == std::string::npos ? 1 : line + 1;
    if (line == std::string::npos) {
      while (start < result.size() &&
             (static_cast<unsigned char>(result[start]) & 0xC0) == 0x80) {
        ++start;
      }
    }
    result.erase(0, start);
  }
  return result;
}
// Reads what the child appends to a capture file while it runs, through its own
// file position (Windows: its own descriptor on the named file; POSIX: pread),
// so the child's shared write position never moves.
class CaptureReader {
  int fd_ = -1;
#ifdef _WIN32
  bool owned_ = false;
#else
  off_t offset_ = 0;
#endif

 public:
  CaptureReader(int descriptor, const std::wstring& path) {
#ifdef _WIN32
    (void)descriptor;
    // _O_TEMPORARY = the delete share the writer's delete-on-close handle
    // requires.
    owned_ = _wsopen_s(&fd_, path.c_str(),
                       _O_RDONLY | _O_BINARY | _O_TEMPORARY | _O_NOINHERIT,
                       _SH_DENYNO, 0) == 0;
    if (!owned_) {
      fd_ = -1;
    }
#else
    (void)path;
    fd_ = descriptor;
#endif
  }
  CaptureReader(const CaptureReader&) = delete;
  CaptureReader& operator=(const CaptureReader&) = delete;
  CaptureReader(CaptureReader&&) = delete;
  CaptureReader& operator=(CaptureReader&&) = delete;
  ~CaptureReader() {
#ifdef _WIN32
    if (owned_) {
      _close(fd_);
    }
#endif
  }
  // Everything appended since the last call, handed to `watch` in chunks.
  void Drain(const std::function<void(std::string_view)>& watch) {
    if (fd_ < 0) {
      return;
    }
    std::array<char, 16384> buffer{};
    for (;;) {
#ifdef _WIN32
      const int count =
          _read(fd_, buffer.data(), static_cast<unsigned>(buffer.size()));
#else
      const auto count = ::pread(fd_, buffer.data(), buffer.size(), offset_);
#endif
      if (count <= 0) {
        return;
      }
#ifndef _WIN32
      offset_ += count;
#endif
      watch(std::string_view(buffer.data(), static_cast<size_t>(count)));
    }
  }
};  // The watch thread of one capture: drains the output file every 50 ms and
    // once more after
// the child exits (joined on every exit path, a launch failure included).
class CaptureWatch {
  std::mutex mutex_;
  std::condition_variable wake_;
  bool finished_ = false;
  std::thread thread_;

 public:
  CaptureWatch(int descriptor, const std::wstring& path,
               const std::function<void(std::string_view)>& watch) {
    thread_ = std::thread([this, descriptor, &path, &watch] {
      CaptureReader reader(descriptor, path);
      std::unique_lock lock(mutex_);
      for (;;) {
        const bool last = finished_;
        lock.unlock();
        reader.Drain(watch);
        lock.lock();
        if (last) {
          return;
        }
        wake_.wait_for(lock, std::chrono::milliseconds(50));
      }
    });
  }
  CaptureWatch(const CaptureWatch&) = delete;
  CaptureWatch& operator=(const CaptureWatch&) = delete;
  CaptureWatch(CaptureWatch&&) = delete;
  CaptureWatch& operator=(CaptureWatch&&) = delete;
  ~CaptureWatch() {
    {
      const std::lock_guard lock(mutex_);
      finished_ = true;
    }
    wake_.notify_all();
    thread_.join();
  }
};
#ifdef _WIN32
struct HandleGuard {
  HANDLE handle = nullptr;
  HandleGuard() = default;
  explicit HandleGuard(HANDLE value) : handle(value) {}
  HandleGuard(const HandleGuard&) = delete;
  HandleGuard& operator=(const HandleGuard&) = delete;
  HandleGuard(HandleGuard&& other) noexcept : handle(other.handle) {
    other.handle = nullptr;
  }
  HandleGuard& operator=(HandleGuard&& other) noexcept {
    if (this != &other) {
      if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
        CloseHandle(handle);
      }
      handle = other.handle;
      other.handle = nullptr;
    }
    return *this;
  }
  ~HandleGuard() {
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
  }
  [[nodiscard]] HANDLE Get() const { return handle; }
};
struct AttrListGuard {
  LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
  explicit AttrListGuard(LPPROC_THREAD_ATTRIBUTE_LIST value) : list(value) {}
  AttrListGuard(const AttrListGuard&) = delete;
  AttrListGuard& operator=(const AttrListGuard&) = delete;
  ~AttrListGuard() {
    if (list != nullptr) {
      DeleteProcThreadAttributeList(list);
    }
  }
};
std::expected<std::wstring, std::string> Utf8ToWide(std::string_view text) {
  if (text.empty()) {
    return std::wstring{};
  }
  const int needed = MultiByteToWideChar(
      CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  if (needed <= 0) {
    return std::unexpected("invalid UTF-8 tool argument");
  }
  std::wstring out(static_cast<size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                      out.data(), needed);
  return out;
}
std::string QuoteWindowsCommand(const std::vector<std::string>& arguments) {
  std::string command;
  for (size_t i = 0; i < arguments.size(); ++i) {
    if (i > 0) {
      command += ' ';
    }
    command += '"';
    size_t slashes = 0;
    for (const char c : arguments[i]) {
      if (c == '\\') {
        ++slashes;
        continue;
      }
      command.append(slashes * (c == '"' ? 2U : 1U), '\\');
      slashes = 0;
      if (c == '"') {
        command += '\\';
      }
      command += c;
    }
    command.append(slashes * 2U, '\\');
    command += '"';
  }
  return command;
}
std::expected<HandleGuard, std::string> InheritableFileHandle(FILE* file) {
  const intptr_t osf = _get_osfhandle(Descriptor(file));
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  auto* const source = reinterpret_cast<HANDLE>(osf);
  if (osf == -1 || source == INVALID_HANDLE_VALUE) {
    return std::unexpected("cannot obtain tool stream handle");
  }
  HANDLE dup = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &dup,
                       0, TRUE, DUPLICATE_SAME_ACCESS)) {
    return std::unexpected("cannot duplicate tool stream handle");
  }
  return HandleGuard(dup);
}
std::wstring WideEnvKey(const std::wstring& entry) {
  if (entry.empty()) {
    return {};
  }
  const size_t eq = entry.find(L'=', entry[0] == L'=' ? 1U : 0U);
  return eq == std::wstring::npos ? entry : entry.substr(0, eq);
}
bool WideIeq(const std::wstring& a, const std::wstring& b) {
  return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                              static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
std::expected<std::wstring, std::string> BuildWindowsEnvironment(
    const std::vector<std::string>* unset_environment,
    const std::vector<std::pair<std::string, std::string>>* set_environment) {
  std::vector<std::wstring> drop_keys{L"AGNI_REGISTRY_TOKEN",
                                      L"CRUX_REGISTRY_TOKEN"};
  if (unset_environment) {
    for (const auto& name : *unset_environment) {
      auto wide = Utf8ToWide(name);
      if (!wide) {
        return std::unexpected(wide.error());
      }
      drop_keys.push_back(std::move(*wide));
    }
  }
  std::vector<std::pair<std::wstring, std::wstring>> updates;
  if (set_environment) {
    for (const auto& [name, value] : *set_environment) {
      auto wname = Utf8ToWide(name);
      if (!wname) {
        return std::unexpected(wname.error());
      }
      auto wvalue = Utf8ToWide(value);
      if (!wvalue) {
        return std::unexpected(wvalue.error());
      }
      drop_keys.push_back(*wname);
      auto it = std::find_if(updates.begin(), updates.end(),
                             [&](const auto& existing) {
                               return WideIeq(existing.first, *wname);
                             });
      if (it != updates.end()) {
        it->second = std::move(*wvalue);
      } else {
        updates.emplace_back(std::move(*wname), std::move(*wvalue));
      }
    }
  }
  struct EnvStringsGuard {
    LPWCH ptr = nullptr;
    ~EnvStringsGuard() {
      if (ptr) {
        FreeEnvironmentStringsW(ptr);
      }
    }
  } raw{GetEnvironmentStringsW()};
  if (!raw.ptr) {
    return std::unexpected("cannot read process environment");
  }
  std::vector<std::wstring> entries;
  for (const wchar_t* cursor = raw.ptr; *cursor != L'\0';) {
    const size_t len = std::wcslen(cursor);
    std::wstring entry(cursor, len);
    cursor += len + 1;
    const auto key = WideEnvKey(entry);
    const bool dropped =
        std::any_of(drop_keys.begin(), drop_keys.end(),
                    [&](const std::wstring& k) { return WideIeq(key, k); });
    if (!dropped) {
      entries.push_back(std::move(entry));
    }
  }
  for (const auto& [name, value] : updates) {
    if (!value.empty()) {
      std::wstring entry;
      entry.reserve(name.size() + 1 + value.size());
      entry = name;
      entry.push_back(L'=');
      entry += value;
      entries.push_back(std::move(entry));
    }
  }
  std::sort(entries.begin(), entries.end(),
            [](const std::wstring& a, const std::wstring& b) {
              const auto ka = WideEnvKey(a);
              const auto kb = WideEnvKey(b);
              return CompareStringOrdinal(
                         ka.data(), static_cast<int>(ka.size()), kb.data(),
                         static_cast<int>(kb.size()), TRUE) == CSTR_LESS_THAN;
            });
  std::wstring block;
  for (const auto& entry : entries) {
    block.append(entry);
    block.push_back(L'\0');
  }
  if (block.empty()) {
    block.push_back(L'\0');
  }
  block.push_back(L'\0');
  return block;
}
#else
std::vector<std::string> BuildPosixEnvironment(
    const std::vector<std::string>* unset_environment,
    const std::vector<std::pair<std::string, std::string>>* set_environment) {
  std::vector<std::string> drop_keys{"AGNI_REGISTRY_TOKEN",
                                     "CRUX_REGISTRY_TOKEN"};
  if (unset_environment) {
    drop_keys.insert(drop_keys.end(), unset_environment->begin(),
                     unset_environment->end());
  }
  std::vector<std::pair<std::string, std::string>> updates;
  if (set_environment) {
    for (const auto& [name, value] : *set_environment) {
      drop_keys.push_back(name);
      bool replaced = false;
      for (auto& existing : updates) {
        if (existing.first == name) {
          existing.second = value;
          replaced = true;
          break;
        }
      }
      if (!replaced) {
        updates.emplace_back(name, value);
      }
    }
  }
  std::vector<std::string> entries;
  for (char** cursor = environ; cursor && *cursor; ++cursor) {
    const std::string_view entry(*cursor);
    const auto eq = entry.find('=');
    const std::string_view key =
        eq == std::string_view::npos ? entry : entry.substr(0, eq);
    const bool dropped =
        std::any_of(drop_keys.begin(), drop_keys.end(),
                    [&](const std::string& k) { return k == key; });
    if (!dropped) {
      entries.emplace_back(entry);
    }
  }
  for (const auto& [name, value] : updates) {
    entries.push_back(name + "=" + value);
  }
  return entries;
}
#endif
std::mutex& SpawnMutex() {
  static std::mutex mu;
  return mu;
}
#ifdef _WIN32
bool RestrictLinkerCpus(HANDLE child, size_t budget) {
  DWORD_PTR parent_mask = 0, child_mask = 0, system_mask = 0;
  if (GetActiveProcessorGroupCount() != 1 ||
      !GetProcessAffinityMask(GetCurrentProcess(), &parent_mask,
                              &system_mask) ||
      !GetProcessAffinityMask(child, &child_mask, &system_mask)) {
    return false;
  }
  auto allowed = child_mask & parent_mask;
  while (static_cast<size_t>(std::popcount(allowed)) > budget) {
    allowed ^= std::bit_floor(allowed);
  }
  return allowed != 0 &&
         (allowed == child_mask || SetProcessAffinityMask(child, allowed));
}
#endif
std::expected<ProcessOutput, std::string> CaptureImpl(
    const std::vector<std::string>& arguments, size_t limit, bool tail,
    unsigned timeout_ms, const std::string* input,
    const std::vector<std::string>* unset_environment,
    const std::vector<std::pair<std::string, std::string>>* set_environment,
    const std::function<void(std::string_view)>* watch, bool tune_priority,
    bool user_program, [[maybe_unused]] size_t cpu_budget) {
#if defined(_WIN32)
  (void)user_program;  // a child's priority class follows the process, not the
                       // thread
#endif
  if (arguments.empty()) {
    return std::unexpected("cannot launch empty command");
  }
  std::wstring watched_path;  // Windows: the watched stdout capture's name
  auto output = watch ? WatchedTemporary(watched_path) : Temporary();
  if (!output) {
    return std::unexpected(output.error());
  }
  auto error = Temporary();
  if (!error) {
    return std::unexpected(error.error());
  }
  File source(nullptr, &std::fclose);
  if (input) {
    auto temp_source = Temporary();
    if (!temp_source) {
      return std::unexpected(temp_source.error());
    }
    source = std::move(*temp_source);
    if (std::fwrite(input->data(), 1, input->size(), source.get()) !=
            input->size() ||
        std::fflush(source.get()) != 0 ||
        std::fseek(source.get(), 0, SEEK_SET) != 0) {
      return std::unexpected("cannot prepare tool input");
    }
  }
  const bool use_custom_env = true;
  (void)unset_environment;
  (void)set_environment;
  int status = 0;
#ifdef _WIN32
  HandleGuard child_process;
  {
    auto h_out = InheritableFileHandle(output->get());
    if (!h_out) {
      return std::unexpected(h_out.error());
    }
    auto h_err = InheritableFileHandle(error->get());
    if (!h_err) {
      return std::unexpected(h_err.error());
    }
    HandleGuard h_in;
    if (source) {
      auto dup_in = InheritableFileHandle(source.get());
      if (!dup_in) {
        return std::unexpected(dup_in.error());
      }
      h_in = std::move(*dup_in);
    } else {
      SECURITY_ATTRIBUTES sa{};
      sa.nLength = sizeof(sa);
      sa.bInheritHandle = TRUE;
      HANDLE nul =
          CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                      &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (nul == INVALID_HANDLE_VALUE) {
        return std::unexpected("cannot open NUL for child input");
      }
      h_in = HandleGuard(nul);
    }
    std::array<HANDLE, 3> handles{h_in.Get(), h_out->Get(), h_err->Get()};
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<std::uint8_t> attr_buffer(attr_size);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    auto* attr_list =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buffer.data());
    if (!InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
      return std::unexpected("cannot initialize process attribute list");
    }
    const AttrListGuard attr_guard(attr_list);
    if (!UpdateProcThreadAttribute(
            attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            static_cast<void*>(handles.data()), handles.size() * sizeof(HANDLE),
            nullptr, nullptr)) {
      return std::unexpected("cannot configure inherited handles");
    }
    auto wide_cmd = Utf8ToWide(QuoteWindowsCommand(arguments));
    if (!wide_cmd) {
      return std::unexpected(wide_cmd.error());
    }
    std::wstring env_block;
    if (use_custom_env) {
      auto built_env =
          BuildWindowsEnvironment(unset_environment, set_environment);
      if (!built_env) {
        return std::unexpected(built_env.error());
      }
      env_block = std::move(*built_env);
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = h_in.Get();
    si.StartupInfo.hStdOutput = h_out->Get();
    si.StartupInfo.hStdError = h_err->Get();
    si.lpAttributeList = attr_list;
    PROCESS_INFORMATION pi{};
    BOOL launched = FALSE;
    {
      const std::lock_guard<std::mutex> lock(SpawnMutex());
      const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW |
                          (use_custom_env ? CREATE_UNICODE_ENVIRONMENT : 0) |
                          (tune_priority ? CREATE_SUSPENDED : 0);
      launched = CreateProcessW(
          nullptr, wide_cmd->data(), nullptr, nullptr, TRUE, flags,
          use_custom_env ? static_cast<void*>(env_block.data()) : nullptr,
          nullptr, &si.StartupInfo, &pi);
    }
    if (!launched) {
      return std::unexpected("cannot launch " + arguments[0]);
    }
    const HandleGuard child_thread(pi.hThread);
    child_process = HandleGuard(pi.hProcess);
    if (tune_priority) {
      TuneChild(child_process.Get());
      if (cpu_budget && !RestrictLinkerCpus(child_process.Get(), cpu_budget)) {
        TerminateProcess(child_process.Get(), 1);
        WaitForSingleObject(child_process.Get(), INFINITE);
        return ProcessOutput{1, {}, "cannot apply the Windows linker CPU budget\n"};
      }
      if (ResumeThread(child_thread.Get()) == static_cast<DWORD>(-1)) {
        TerminateProcess(child_process.Get(), 1);
        WaitForSingleObject(child_process.Get(), INFINITE);
        return std::unexpected("cannot resume " + arguments[0]);
      }
    }
  }
  {
    std::optional<CaptureWatch> watching;
    if (watch) {
      watching.emplace(Descriptor(output->get()), watched_path, *watch);
    }
    const DWORD wait_limit =
        timeout_ms == 0 ? INFINITE : static_cast<DWORD>(timeout_ms);
    const bool late =
        WaitForSingleObject(child_process.Get(), wait_limit) != WAIT_OBJECT_0;
    DWORD code = 0;
    if (late) {
      TerminateProcess(child_process.Get(), 1);
      WaitForSingleObject(child_process.Get(), INFINITE);
      return std::unexpected(arguments[0] + " timed out after " +
                             TimeoutText(timeout_ms));
    }
    GetExitCodeProcess(child_process.Get(), &code);
    status = static_cast<int>(code);
  }
#else
  std::vector<const char*> argv;
  argv.reserve(arguments.size() + 1);
  for (const auto& a : arguments) {
    argv.push_back(a.c_str());
  }
  argv.push_back(nullptr);
  std::vector<std::string> env_entries;
  std::vector<char*> envp;
  if (use_custom_env) {
    env_entries = BuildPosixEnvironment(unset_environment, set_environment);
    envp.reserve(env_entries.size() + 1);
    for (auto& entry : env_entries) {
      envp.push_back(entry.data());
    }
    envp.push_back(nullptr);
  }
  const int out_fd = Descriptor(output->get());
  const int err_fd = Descriptor(error->get());
  const int in_fd = source ? Descriptor(source.get()) : -1;
  std::fflush(output->get());
  std::fflush(error->get());
  if (source) {
    std::fflush(source.get());
  }
  pid_t pid = -1;
  const auto spawn = [&] {
    const std::lock_guard<std::mutex> lock(SpawnMutex());
    pid = fork();
    if (pid == 0) {
      if (in_fd >= 0 && dup2(in_fd, 0) < 0) {
        _exit(127);
      }
      if (dup2(out_fd, 1) < 0 || dup2(err_fd, 2) < 0) {
        _exit(127);
      }
      if (tune_priority) {
        TuneChild(nullptr);
      }
      if (use_custom_env) {
        execve(argv[0], const_cast<char* const*>(argv.data()), envp.data());
      } else {
        execv(argv[0], const_cast<char* const*>(argv.data()));
      }
      _exit(127);
    }
  };
  if (user_program && !tune_priority) {
    RunAtProcessPriority(
        spawn);  // not the lowered nice of a pool worker thread
  } else {
    spawn();  // toolchain child: inherits this thread's (possibly lowered) nice
  }
  if (pid < 0) {
    return std::unexpected("fork failed");
  }
  {
    std::optional<CaptureWatch> watching;
    if (watch) {
      watching.emplace(out_fd, watched_path, *watch);
    }
    int wait_status = 0;
    if (timeout_ms != 0) {
      const auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(timeout_ms);
      for (;;) {
        const auto done = waitpid(pid, &wait_status, WNOHANG);
        if (done < 0) {
          return std::unexpected("waitpid failed");
        }
        if (done == pid) {
          break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
          kill(pid, SIGKILL);
          waitpid(pid, &wait_status, 0);
          return std::unexpected(arguments[0] + " timed out after " +
                                 TimeoutText(timeout_ms));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    } else if (waitpid(pid, &wait_status, 0) < 0) {
      return std::unexpected("waitpid failed");
    }
    status = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status)
                                    : 128 + WTERMSIG(wait_status);
  }
#endif
  ProcessOutput result{status, {}, {}};
  auto out = Contents(output->get(), limit, result.truncated, tail);
  if (!out) {
    return std::unexpected(out.error());
  }
  auto err = Contents(error->get(), limit, result.truncated, tail);
  if (!err) {
    return std::unexpected(err.error());
  }
  result.out = std::move(*out);
  result.err = std::move(*err);
  return result;
}
}  // namespace

std::expected<ProcessOutput, std::string> TryCaptureProcess(
    const std::vector<std::string>& arguments, size_t limit, bool tail,
    unsigned timeout_ms, const std::string* input,
    const std::vector<std::string>* unset_environment,
    const std::vector<std::pair<std::string, std::string>>* set_environment,
    const std::function<void(std::string_view)>* watch, bool tune_priority,
    bool user_program) {
  return CaptureImpl(arguments, limit, tail, timeout_ms, input,
                     unset_environment, set_environment, watch, tune_priority,
                     user_program, 0);
}

// Wave R6: remove once callers use Try*
ProcessOutput CaptureProcess(
    const std::vector<std::string>& arguments, size_t limit, bool tail,
    unsigned timeout_ms, const std::string* input,
    const std::vector<std::string>* unset_environment,
    const std::vector<std::pair<std::string, std::string>>* set_environment,
    const std::function<void(std::string_view)>* watch, bool tune_priority,
    bool user_program) {
  auto result = TryCaptureProcess(arguments, limit, tail, timeout_ms, input,
                                  unset_environment, set_environment, watch,
                                  tune_priority, user_program);
  if (!result) {
    throw std::runtime_error(result.error());
  }
  return std::move(*result);
}

std::expected<ProcessOutput, std::string> TryCaptureLinker(
    const std::vector<std::string>& arguments, size_t cpu_budget) {
  return CaptureImpl(arguments, SIZE_MAX, false, 0, nullptr, nullptr, nullptr,
                     nullptr, true, false, cpu_budget);
}

// Wave R6: remove once callers use Try*
ProcessOutput CaptureLinker(const std::vector<std::string>& arguments,
                            size_t cpu_budget) {
  auto result = TryCaptureLinker(arguments, cpu_budget);
  if (!result) {
    throw std::runtime_error(result.error());
  }
  return std::move(*result);
}
}  // namespace crux
