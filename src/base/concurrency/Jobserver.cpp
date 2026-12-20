#include "base/concurrency/Jobserver.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "platform/Environment.hpp"
#include "support/count/ParseCount.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace Agni {
namespace fs = std::filesystem;

namespace {
bool JobserverDisabled() {
  const auto val = TryEnvironmentValue("AGNI_INTERNAL_JOBSERVER");
  return val && *val && (**val == "0" || **val == "off");
}

size_t MaxGlobalJobs(bool& custom) {
  if (const auto env = TryAgniEnv("MAX_GLOBAL_JOBS");
      env && *env && !(*env)->empty()) {
    if (const auto parsed = Agni::ParseCount(**env); parsed && *parsed > 0) {
      custom = true;
      return std::clamp<size_t>(*parsed, 1, 1024);
    }
  }
  custom = false;
  const size_t avail = AvailableCpus();
  const size_t headroom = avail > 2 ? avail - 2 : avail;
  return std::max<size_t>(1, std::min(headroom, PhysicalCpus()));
}

fs::path DefaultJobserverDir(bool custom, size_t cap) {
  if (const auto override_dir =
          TryEnvironmentValue("AGNI_INTERNAL_JOBSERVER_DIR");
      override_dir && *override_dir && !(*override_dir)->empty()) {
    return fs::path(**override_dir);
  }
  const std::string leaf = custom ? ("agni-jobserver-v1-" + std::to_string(cap))
                                  : std::string("agni-jobserver-v1");
#ifdef _WIN32
  if (const auto local = TryEnvironmentValue("LOCALAPPDATA");
      local && *local && !(*local)->empty()) {
    return fs::path(**local) / "agni" / leaf;
  }
  std::error_code ec;
  const fs::path temp = fs::temp_directory_path(ec);
  if (ec || temp.empty()) {
    return {};
  }
  return temp / leaf;
#else
  if (const auto xdg = TryEnvironmentValue("XDG_RUNTIME_DIR");
      xdg && *xdg && !(*xdg)->empty()) {
    return fs::path(**xdg) / leaf;
  }
  if (const auto home = TryEnvironmentValue("HOME");
      home && *home && !(*home)->empty()) {
    return fs::path(**home) / ".cache" / "agni" /
           (leaf + "-" + std::to_string(::geteuid()));
  }
  return fs::path("/tmp") / (leaf + "-" + std::to_string(::geteuid()));
#endif
}

bool EnsureSafeLockDir(const fs::path& dir) {
  if (dir.empty()) {
    return false;
  }
#ifdef _WIN32
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    return false;
  }
  const DWORD attrs = GetFileAttributesW(dir.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
         (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
#else
  std::error_code ec;
  if (const auto parent = dir.parent_path(); !parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      return false;
    }
  }
  const bool created = ::mkdir(dir.c_str(), 0700) == 0;
  if (!created && errno != EEXIST) {
    return false;
  }
  if (created) {
    (void)::chmod(dir.c_str(), 0700);
  }
  struct stat st{};
  if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != ::geteuid()) {
    return false;
  }
  if ((st.st_mode & 0022) != 0) {
    if (::chmod(dir.c_str(), 0700) != 0 || ::lstat(dir.c_str(), &st) != 0 ||
        !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() ||
        (st.st_mode & 0022) != 0) {
      return false;
    }
  }
  return true;
#endif
}

// True when `dir` is our own directory that stays group / other writable after
// chmod 0700: a filesystem without POSIX modes (WSL /mnt/c, some network
// mounts) reports 0777 whatever chmod sets, so ensure_safe_lock_dir refuses it
// and the jobserver is off.
bool LockDirNotPrivate([[maybe_unused]] const fs::path& dir) {
#ifdef _WIN32
  return false;
#else
  struct stat st{};
  return !dir.empty() && ::lstat(dir.c_str(), &st) == 0 &&
         S_ISDIR(st.st_mode) && st.st_uid == ::geteuid() &&
         (st.st_mode & 0022) != 0;
#endif
}

#ifdef _WIN32
using LockHandle = HANDLE;
inline LockHandle InvalidLockHandle() noexcept { return INVALID_HANDLE_VALUE; }

LockHandle OpenSlotFile(const fs::path& path) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return INVALID_HANDLE_VALUE;
  }
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(h, &info) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    CloseHandle(h);
    return INVALID_HANDLE_VALUE;
  }
  return h;
}

bool TryLockSlotFile(LockHandle h) {
  OVERLAPPED ov{};
  return LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
                    1, 0, &ov) != 0;
}

void UnlockSlotFile(LockHandle h) {
  OVERLAPPED ov{};
  UnlockFileEx(h, 0, 1, 0, &ov);
}

void CloseSlotFile(LockHandle h) {
  if (h != INVALID_HANDLE_VALUE) {
    CloseHandle(h);
  }
}
#else
using LockHandle = int;
inline LockHandle InvalidLockHandle() noexcept { return -1; }

LockHandle OpenSlotFile(const fs::path& path) {
  int fd = -1;
  do {
    fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return -1;
  }
  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    return -1;
  }
  return fd;
}

bool TryLockSlotFile(LockHandle fd) {
  int status = 0;
  do {
    status = ::flock(fd, LOCK_EX | LOCK_NB);
  } while (status != 0 && errno == EINTR);
  return status == 0;
}

void UnlockSlotFile(LockHandle fd) {
  int status = 0;
  do {
    status = ::flock(fd, LOCK_UN);
  } while (status != 0 && errno == EINTR);
}

void CloseSlotFile(LockHandle fd) {
  if (fd >= 0) {
    ::close(fd);
  }
}
#endif

struct SlotState {
  LockHandle handle = InvalidLockHandle();
  bool in_use = false;
  bool unusable = false;
};

}  // namespace
struct Jobserver::Impl {
  fs::path dir;
  size_t cap = 0;
  bool custom = false;
  bool active = false;
  std::mutex mutex;
  std::atomic<size_t> next_hint{0};
  std::vector<SlotState> slots;

  Impl(fs::path dir_in, size_t cap_in, bool custom_in)
      : dir(std::move(dir_in)),
        cap(cap_in),
        custom(custom_in),
        active(cap_in > 0 && EnsureSafeLockDir(dir)),
        slots(active ? cap_in : 0) {}

  ~Impl() {
    for (auto& slot : slots) {
      if (slot.handle != InvalidLockHandle()) {
        if (slot.in_use) {
          UnlockSlotFile(slot.handle);
        }
        CloseSlotFile(slot.handle);
        slot.handle = InvalidLockHandle();
      }
    }
  }

  bool TryLockSlot(size_t k) {
    auto& slot = slots[k];
    if (slot.in_use || slot.unusable) {
      return false;
    }
    if (slot.handle == InvalidLockHandle()) {
      slot.handle = OpenSlotFile(dir / ("slot-" + std::to_string(k) + ".lock"));
      if (slot.handle == InvalidLockHandle()) {
        slot.unusable = true;
        return false;
      }
    }
    if (TryLockSlotFile(slot.handle)) {
      slot.in_use = true;
      return true;
    }
    return false;
  }
};

Jobserver::Jobserver(fs::path dir, size_t capacity, bool custom_cap)
    : impl_(std::make_unique<Impl>(std::move(dir), capacity, custom_cap)) {}

Jobserver::~Jobserver() = default;

size_t Jobserver::Capacity() const noexcept { return impl_ ? impl_->cap : 0; }

bool Jobserver::Enabled() const noexcept { return impl_ && impl_->active; }

bool Jobserver::CustomCapacity() const noexcept {
  return impl_ && impl_->custom;
}

std::optional<size_t> Jobserver::TryAcquireOne() {
  if (!Enabled() || impl_->cap == 0) {
    return std::nullopt;
  }
  std::lock_guard lock(impl_->mutex);
  const size_t start =
      impl_->next_hint.fetch_add(1, std::memory_order_relaxed) % impl_->cap;
  for (size_t offset = 0; offset < impl_->cap; ++offset) {
    const size_t k = (start + offset) % impl_->cap;
    if (impl_->TryLockSlot(k)) {
      return k;
    }
  }
  return std::nullopt;
}

void Jobserver::ReleaseOne(size_t k) {
  if (!Enabled()) {
    return;
  }
  std::lock_guard lock(impl_->mutex);
  if (k < impl_->slots.size() &&
      impl_->slots[k].handle != InvalidLockHandle() && impl_->slots[k].in_use) {
    UnlockSlotFile(impl_->slots[k].handle);
    impl_->slots[k].in_use = false;
  }
}

Jobserver& DefaultJobserver() {
  static Jobserver instance = []() {
    if (JobserverDisabled()) {
      return Jobserver(fs::path{}, 0, false);
    }
    bool custom = false;
    const size_t cap = MaxGlobalJobs(custom);
    return Jobserver(DefaultJobserverDir(custom, cap), cap, custom);
  }();
  static const bool kWarned = [] {
    if (JobserverDisabled() || instance.Enabled() || instance.Capacity() == 0) {
      return false;
    }
    bool custom = false;
    const size_t cap = MaxGlobalJobs(custom);
    const fs::path dir = DefaultJobserverDir(custom, cap);
    if (!LockDirNotPrivate(dir)) {
      return false;
    }
    // Refusing a shared dir is right (another user could hold every slot), but
    // silently dropping the global job cap surprises: say why, once per
    // process.
    std::fprintf(stderr,
                 "warning: jobserver directory %s stays writable by others "
                 "after chmod 0700 "
                 "(filesystem without POSIX modes?); the cross-process job "
                 "limit is off\n",
                 dir.string().c_str());
    return true;
  }();
  (void)kWarned;
  return instance;
}
JobserverSlot::JobserverSlot(size_t wanted)
    : JobserverSlot(DefaultJobserver(), wanted) {}

JobserverSlot::JobserverSlot(Jobserver& srv, size_t wanted) : server_(&srv) {
  if (wanted == 0) {
    return;
  }
  if (!server_->Enabled()) {
    fallback_count_ = wanted;
    return;
  }
  auto& impl = *server_->impl_;
  const size_t target = std::min(wanted, impl.cap);
  held_.reserve(target);
  std::lock_guard lock(impl.mutex);
  for (size_t k = 0; k < impl.cap && held_.size() < target; ++k) {
    if (impl.TryLockSlot(k)) {
      held_.push_back(k);
    }
  }
}

JobserverSlot::~JobserverSlot() {
  if (!server_ || !server_->Enabled() || held_.empty()) {
    return;
  }
  auto& impl = *server_->impl_;
  std::lock_guard lock(impl.mutex);
  for (const size_t k : held_) {
    if (k < impl.slots.size() && impl.slots[k].handle != InvalidLockHandle() &&
        impl.slots[k].in_use) {
      UnlockSlotFile(impl.slots[k].handle);
      impl.slots[k].in_use = false;
    }
  }
}

size_t JobserverSlot::Count() const noexcept {
  return server_ && server_->Enabled() ? held_.size() : fallback_count_;
}

}  // namespace Agni
