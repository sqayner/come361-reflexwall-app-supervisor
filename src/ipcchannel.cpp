#include "ipcchannel.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace rw {
namespace {

// Uygulama okumadığında biriken giden veri için üst sınır. Aşılırsa yeni
// satırlar atılır: kanal tıkandığında supervisor'ın belleği şişmesin.
constexpr size_t kMaxPending = 64 * 1024;

// Uygulama hiç satır sonu göndermeden veri basarsa gelen tampon büyümesin.
constexpr size_t kMaxLine = 4096;

} // namespace

IpcChannel::~IpcChannel()
{
    close();
}

void IpcChannel::attach(int fd)
{
    close();
    fd_ = fd;
    in_.clear();
    out_.clear();
    if (fd_ >= 0) {
        const int flags = fcntl(fd_, F_GETFL, 0);
        if (flags >= 0)
            fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    }
}

void IpcChannel::close()
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    in_.clear();
    out_.clear();
}

bool IpcChannel::readLines(const std::function<void(const std::string &)> &onLine)
{
    if (fd_ < 0)
        return false;

    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(fd_, buf, sizeof buf);
        if (n > 0) {
            in_.append(buf, static_cast<size_t>(n));
            size_t start = 0;
            for (;;) {
                const size_t nl = in_.find('\n', start);
                if (nl == std::string::npos)
                    break;
                onLine(in_.substr(start, nl - start));
                start = nl + 1;
            }
            in_.erase(0, start);
            if (in_.size() > kMaxLine)
                in_.clear();
            continue;
        }
        if (n == 0)
            return false; // karşı uç kapandı
        if (errno == EINTR)
            continue;
        return errno == EAGAIN || errno == EWOULDBLOCK;
    }
}

void IpcChannel::sendLine(const std::string &line)
{
    if (fd_ < 0)
        return;
    if (out_.size() + line.size() + 1 > kMaxPending) {
        ++dropped_;
        return;
    }
    out_.append(line);
    out_.push_back('\n');
    flush();
}

void IpcChannel::flush()
{
    while (fd_ >= 0 && !out_.empty()) {
        // MSG_NOSIGNAL: uygulama öldüyse SIGPIPE yerine EPIPE dönsün.
        const ssize_t n = ::send(fd_, out_.data(), out_.size(), MSG_NOSIGNAL);
        if (n > 0) {
            out_.erase(0, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        // EAGAIN: socket tamponu dolu, POLLOUT gelince yeniden denenir.
        // EPIPE/ECONNRESET: uygulama kapanmış; veriyi bırak.
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            out_.clear();
        return;
    }
}

} // namespace rw
