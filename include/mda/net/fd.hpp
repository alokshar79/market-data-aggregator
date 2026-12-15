#pragma once

#include <unistd.h>
#include <utility>

namespace mda {

/// Owns one POSIX file descriptor and closes it in the destructor (NFR-2). Move-only: a moved
/// from Fd is empty (get() == -1), so a descriptor is closed exactly once.
class Fd {
public:
  Fd() noexcept = default;
  explicit Fd(int fd) noexcept
      : fd_(fd) {}
  Fd(Fd&& other) noexcept
      : fd_(std::exchange(other.fd_, -1)) {}
  Fd& operator=(Fd&& other) noexcept {
    if (this != &other) {
      reset();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  ~Fd() { reset(); }

  int get() const noexcept { return fd_; }
  explicit operator bool() const noexcept { return fd_ >= 0; }

  /// Closes the descriptor now, if there is one.
  void reset() noexcept {
    if (fd_ >= 0) {
      ::close(fd_); // A close error cannot be acted on here; the descriptor is released anyway.
      fd_ = -1;
    }
  }

private:
  int fd_ = -1;
};

} // namespace mda
