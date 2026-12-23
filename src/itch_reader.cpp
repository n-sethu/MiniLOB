#include <zlib.h>

#include <cstdio>
#include <cstring>
#include <stdexcept>

#include "minilob/itch.hpp"

namespace minilob::itch {

FileReader::FileReader(const std::string& path, std::size_t buffer_bytes)
    : buf_(buffer_bytes < (1 << 17) ? (1 << 17) : buffer_bytes) {
  gzFile f = path == "-" ? gzdopen(fileno(stdin), "rb") : gzopen(path.c_str(), "rb");
  if (f == nullptr) throw std::runtime_error("cannot open " + path);
  gzbuffer(f, 1 << 20);
  file_ = f;
}

FileReader::~FileReader() {
  if (file_ != nullptr) gzclose(static_cast<gzFile>(file_));
}

// Makes at least `need` unread bytes available. Returns false if the file
// ends first.
bool FileReader::fill(std::size_t need) {
  while (end_ - pos_ < need) {
    if (eof_) return false;
    if (pos_ > 0) {
      std::memmove(buf_.data(), buf_.data() + pos_, end_ - pos_);
      end_ -= pos_;
      pos_ = 0;
    }
    const auto room = static_cast<unsigned>(buf_.size() - end_);
    const int n = gzread(static_cast<gzFile>(file_), buf_.data() + end_, room);
    if (n < 0) {
      int code = 0;
      const char* msg = gzerror(static_cast<gzFile>(file_), &code);
      throw std::runtime_error(std::string("read error: ") + (msg ? msg : "unknown"));
    }
    if (n == 0) eof_ = true;
    end_ += static_cast<std::size_t>(n);
  }
  return true;
}

bool FileReader::next(Bytes& msg) {
  if (!fill(2)) {
    if (end_ == pos_) return false;
    throw std::runtime_error("truncated file: partial length prefix");
  }
  const std::size_t len = (std::size_t{buf_[pos_]} << 8) | buf_[pos_ + 1];
  if (!fill(2 + len)) throw std::runtime_error("truncated file: partial message");
  msg = Bytes(buf_.data() + pos_ + 2, len);
  pos_ += 2 + len;
  ++messages_;
  return true;
}

}  // namespace minilob::itch
