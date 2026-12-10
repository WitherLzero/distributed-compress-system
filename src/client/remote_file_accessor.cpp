#include "compress/remote_file_accessor.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace compress {

CompressErr RemoteFileAccessor::Pread(const std::string& path, std::uint64_t offset, char* buf,
                                      std::size_t cap, std::size_t* out_len) noexcept {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return CompressErr::kIo;
  }
  std::size_t done = 0;
  while (done < cap) {
    const ssize_t n =
        ::pread(fd, buf + done, cap - done, static_cast<off_t>(offset + done));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      ::close(fd);
      return CompressErr::kIo;
    }
    if (n == 0) {
      break;  // EOF：末尾截断，带回实际可读量
    }
    done += static_cast<std::size_t>(n);
  }
  ::close(fd);
  *out_len = done;
  return CompressErr::kOk;
}

CompressErr RemoteFileAccessor::FileSize(const std::string& path,
                                         std::uint64_t* out_size) noexcept {
  struct stat st;
  if (::stat(path.c_str(), &st) != 0) {
    return CompressErr::kIo;
  }
  *out_size = static_cast<std::uint64_t>(st.st_size);
  return CompressErr::kOk;
}

}  // namespace compress
