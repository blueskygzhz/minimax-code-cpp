#pragma once

// Descriptor-backed std::streambuf pair for the ACP stdio transport. FdInBuf polls, so a reader
// can be told to stop: once the stop flag is set it reports end of input. FdOutBuf buffers
// writes and sends them on sync(), which the JSON-RPC connection calls after every message.

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <mutex>
#include <streambuf>

#include <poll.h>
#include <unistd.h>

namespace mcode::acp {

class FdInBuf : public std::streambuf {
 public:
  // Does not own `fd`.
  FdInBuf(int fd, const std::atomic<bool>& stop) : fd_(fd), stop_(stop) {}

 protected:
  int_type underflow() override {
    if (gptr() < egptr()) return traits_type::to_int_type(*gptr());
    for (;;) {
      if (stop_.load()) return traits_type::eof();
      pollfd entry{fd_, POLLIN, 0};
      const int ready = poll(&entry, 1, kPollSliceMs);
      if (ready < 0) {
        if (errno == EINTR) continue;
        return traits_type::eof();
      }
      if (ready == 0) continue;
      const ssize_t n = read(fd_, buffer_, sizeof(buffer_));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return traits_type::eof();
      setg(buffer_, buffer_, buffer_ + n);
      return traits_type::to_int_type(*gptr());
    }
  }

 private:
  static constexpr int kPollSliceMs = 50;
  int fd_;
  const std::atomic<bool>& stop_;
  char buffer_[8192];
};

class FdOutBuf : public std::streambuf {
 public:
  // Owns `fd` until Close().
  explicit FdOutBuf(int fd) : fd_(fd) { setp(buffer_, buffer_ + sizeof(buffer_)); }
  ~FdOutBuf() override { Close(); }

  FdOutBuf(const FdOutBuf&) = delete;
  FdOutBuf& operator=(const FdOutBuf&) = delete;

  // Sends what is buffered, then closes the descriptor: the peer reads end of input.
  void Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) return;
    FlushLocked();
    close(fd_);
    fd_ = -1;
  }

 protected:
  int_type overflow(int_type ch) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!FlushLocked()) return traits_type::eof();
    if (!traits_type::eq_int_type(ch, traits_type::eof())) {
      *pptr() = traits_type::to_char_type(ch);
      pbump(1);
    }
    return traits_type::not_eof(ch);
  }

  int sync() override {
    std::lock_guard<std::mutex> lock(mutex_);
    return FlushLocked() ? 0 : -1;
  }

 private:
  // Writes the buffered bytes; the caller holds mutex_.
  bool FlushLocked() {
    const char* data = pbase();
    std::size_t left = static_cast<std::size_t>(pptr() - pbase());
    while (left > 0) {
      if (fd_ < 0) return false;
      const ssize_t n = write(fd_, data, left);
      if (n < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      data += n;
      left -= static_cast<std::size_t>(n);
    }
    setp(buffer_, buffer_ + sizeof(buffer_));
    return true;
  }

  std::mutex mutex_;
  int fd_;
  char buffer_[8192];
};

}  // namespace mcode::acp
