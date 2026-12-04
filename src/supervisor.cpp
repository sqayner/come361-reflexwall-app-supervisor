#include "supervisor.h"

#include "logger.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <cstdlib>
#include <string>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace rw {
namespace {

// Self-pipe: sinyal işleyicisinin ana döngüyü uyandırmak için kullandığı kanal.
int g_sigPipe[2] = { -1, -1 };

void signalHandler(int sig)
{
    // Async-signal-safe: yalnızca write.
    const unsigned char byte = static_cast<unsigned char>(sig);
    (void)!write(g_sigPipe[1], &byte, 1);
}

double monotonic()
{
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

// Döngünün uyanma aralığı. Sinyaller self-pipe ile hemen uyandırır; bu süre
// yalnızca "kaçan" bir SIGCHLD olsa bile çocuğun en geç ne kadar sonra
// toplanacağını belirler.
constexpr int kPollIntervalMs = 250;

// "SS:DD:ss.mmm" biçiminde yerel saat; ACK mesajında supervisor'ın saatini
// arayüze göstermek için.
std::string clockNow()
{
    struct timespec ts {};
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tmv {};
    localtime_r(&ts.tv_sec, &tmv);
    char buf[32];
    const size_t n = strftime(buf, sizeof buf, "%H:%M:%S", &tmv);
    snprintf(buf + n, sizeof buf - n, ".%03ld", ts.tv_nsec / 1000000);
    return buf;
}

std::string trimmed(const char *s)
{
    std::string out(s);
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

// Kabuk geleneği: normal çıkışta çıkış kodu, sinyalle ölümde 128 + sinyal.
int shellExitCode(const ExitStatus &st)
{
    if (st.kind == ExitStatus::Kind::Exited)
        return st.code;
    if (st.kind == ExitStatus::Kind::Signalled)
        return 128 + st.signal;
    return 0;
}

} // namespace

Supervisor::Supervisor(const Options &opt)
    : opt_(opt)
{
}

bool Supervisor::installSignalHandling(std::string *error)
{
    if (pipe2(g_sigPipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        *error = std::string("sinyal pipe'ı açılamadı: ") + strerror(errno);
        return false;
    }

    struct sigaction sa {};
    sa.sa_handler = signalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;

    for (int sig : { SIGTERM, SIGINT, SIGHUP, SIGUSR1, SIGCHLD }) {
        if (sigaction(sig, &sa, nullptr) != 0) {
            *error = std::string("sigaction(") + strsignal(sig) + "): " + strerror(errno);
            return false;
        }
    }

    // Uygulama çıktı pipe'ı kapandığında write hatası alalım, ölmeyelim.
    signal(SIGPIPE, SIG_IGN);
    return true;
}

Supervisor::Event Supervisor::processPendingSignals()
{
    Event result = Event::None;

    unsigned char buf[32];
    for (;;) {
        const ssize_t n = read(g_sigPipe[0], buf, sizeof buf);
        if (n > 0) {
            for (ssize_t i = 0; i < n; ++i) {
                switch (buf[i]) {
                case SIGTERM:
                case SIGINT:
                    if (!stopRequested_) {
                        stopRequested_ = true;
                        stopSignal_ = buf[i];
                        RW_LOG_INFO("%s alındı: uygulama durdurulup çıkılıyor",
                                    strsignal(buf[i]));
                    }
                    result = Event::StopRequested;
                    break;
                case SIGHUP:
                    RW_LOG_INFO("SIGHUP alındı: uygulama yeniden başlatılıyor");
                    if (result != Event::StopRequested)
                        result = Event::RestartRequested;
                    break;
                case SIGUSR1:
                    logStats();
                    break;
                case SIGCHLD:
                    // Çocuk her döngüde reap() ile toplanıyor; bu bayt yalnızca
                    // poll'u hemen uyandırmak için.
                    break;
                default:
                    break;
                }
            }
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        break; // EAGAIN veya EOF
    }

    return result;
}

Supervisor::Event Supervisor::waitForChildExit()
{
    for (;;) {
        // Tek bir poll() üç kaynağı birden bekler:
        //   self-pipe  : sinyaller (SIGTERM, SIGCHLD, ...)
        //   çıktı pipe : uygulamanın stdout/stderr'i
        //   socketpair : heartbeat (gelen) ve log/ACK (giden)
        struct pollfd fds[3];
        int nfds = 0;
        int outIdx = -1;
        int ipcIdx = -1;

        fds[nfds].fd = g_sigPipe[0];
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        ++nfds;

        const int outFd = child_.outputFd();
        if (outFd >= 0) {
            outIdx = nfds;
            fds[nfds].fd = outFd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            ++nfds;
        }

        if (ipc_.isOpen()) {
            ipcIdx = nfds;
            fds[nfds].fd = ipc_.fd();
            fds[nfds].events = static_cast<short>(POLLIN | (ipc_.wantsWrite() ? POLLOUT : 0));
            fds[nfds].revents = 0;
            ++nfds;
        }

        const int rc = poll(fds, static_cast<nfds_t>(nfds), kPollIntervalMs);
        if (rc < 0 && errno != EINTR) {
            RW_LOG_WARN("poll: %s", strerror(errno));
            // Döngüyü döndürmeye devam et; reap yine de çalışır.
        }

        if (outIdx >= 0 && (fds[outIdx].revents & (POLLIN | POLLHUP | POLLERR)))
            child_.drainOutput();

        if (ipcIdx >= 0)
            serviceIpc(fds[ipcIdx].revents);

        const Event sigEvent = processPendingSignals();

        // Döngü en geç 250 ms'de bir uyandığı için ayrı bir zamanlayıcıya
        // gerek yok: heartbeat denetimi her turda yapılır.
        checkHeartbeat();

        const ExitStatus st = child_.reap();
        if (st.kind != ExitStatus::Kind::Running) {
            lastChildUptime_ = monotonic() - childStart_;
            childUptimeTotal_ += lastChildUptime_;
            lastStatus_ = st;
            lastExit_ = st.describe();

            // Çocuğun son çıktısını da loga al, sonra IPC'yi kapat: ölü
            // uygulamaya log göndermenin anlamı yok. Bu satırlar log geçmişinde
            // kalır ve bir SONRAKİ örnek açılınca onun arayüzünde görünür.
            child_.drainOutput();
            detachIpc();

            if (watchdogFired_) {
                RW_LOG_ERROR("uygulama donduğu için öldürüldü (heartbeat zaman aşımı): %s "
                             "(çalışma süresi %.1f sn)",
                             lastExit_.c_str(), lastChildUptime_);
            } else if (st.isCrash()) {
                RW_LOG_ERROR("uygulama çöktü: %s (çalışma süresi %.1f sn)",
                             lastExit_.c_str(), lastChildUptime_);
            } else if (st.isClean()) {
                RW_LOG_INFO("uygulama kendi kapandı: %s (çalışma süresi %.1f sn)",
                            lastExit_.c_str(), lastChildUptime_);
            } else {
                RW_LOG_WARN("uygulama hata ile çıktı: %s (çalışma süresi %.1f sn)",
                            lastExit_.c_str(), lastChildUptime_);
            }

            // Açılışta mı çöktü? Bekleme süresinin katlanıp katlanmayacağını
            // bu belirler.
            if (!st.isClean() && lastChildUptime_ < opt_.startupGrace)
                ++consecutiveFailures_;
            else
                consecutiveFailures_ = 0;

            return Event::ChildExited;
        }

        if (sigEvent == Event::StopRequested) {
            stopChild();
            return Event::StopRequested;
        }
        if (sigEvent == Event::RestartRequested) {
            stopChild();
            return Event::RestartRequested;
        }
    }
}

void Supervisor::stopChild()
{
    if (!child_.running())
        return;

    RW_LOG_INFO("uygulamaya SIGTERM gönderiliyor (pid %d)", static_cast<int>(child_.pid()));
    child_.sendSignal(SIGTERM);

    const double deadline = monotonic() + opt_.stopTimeout;
    bool killed = false;

    while (child_.running()) {
        const double remaining = deadline - monotonic();
        if (remaining <= 0.0 && !killed) {
            RW_LOG_WARN("uygulama %.1f sn içinde kapanmadı: SIGKILL", opt_.stopTimeout);
            child_.sendSignal(SIGKILL);
            killed = true;
        }

        struct pollfd fds[2];
        int nfds = 0;
        fds[nfds].fd = g_sigPipe[0];
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        ++nfds;
        const int outFd = child_.outputFd();
        if (outFd >= 0) {
            fds[nfds].fd = outFd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            ++nfds;
        }

        int timeoutMs = kPollIntervalMs;
        if (!killed && remaining > 0.0)
            timeoutMs = std::min<int>(kPollIntervalMs, static_cast<int>(remaining * 1000.0) + 1);

        poll(fds, static_cast<nfds_t>(nfds), timeoutMs);

        if (outFd >= 0 && nfds == 2 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR)))
            child_.drainOutput();

        // Durdurma sırasında gelen sinyaller de okunur (ikinci bir SIGTERM
        // beklemeyi uzatmaz, SIGKILL zamanlayıcısı zaten işliyor).
        processPendingSignals();

        const ExitStatus st = child_.reap();
        if (st.kind != ExitStatus::Kind::Running) {
            lastChildUptime_ = monotonic() - childStart_;
            childUptimeTotal_ += lastChildUptime_;
            lastStatus_ = st;
            lastExit_ = st.describe();
            child_.drainOutput();
            detachIpc();
            RW_LOG_INFO("uygulama durdu: %s (çalışma süresi %.1f sn)",
                        lastExit_.c_str(), lastChildUptime_);
            return;
        }
    }
}

double Supervisor::restartDelay() const
{
    if (consecutiveFailures_ <= 1)
        return opt_.restartDelay;

    // Üst üste açılışta çöküyorsa: 3, 6, 12, 24 ... --max-backoff'a kadar.
    const double factor = std::pow(2.0, static_cast<double>(consecutiveFailures_ - 1));
    return std::min(opt_.restartDelay * factor, opt_.maxBackoff);
}

Supervisor::Event Supervisor::sleepInterruptible(double seconds)
{
    const double deadline = monotonic() + seconds;

    while (!stopRequested_) {
        const double remaining = deadline - monotonic();
        if (remaining <= 0.0)
            break;

        struct pollfd pfd {};
        pfd.fd = g_sigPipe[0];
        pfd.events = POLLIN;

        const int timeoutMs = static_cast<int>(remaining * 1000.0) + 1;
        poll(&pfd, 1, timeoutMs);

        const Event ev = processPendingSignals();
        if (ev == Event::StopRequested || ev == Event::RestartRequested)
            return ev;
    }

    return stopRequested_ ? Event::StopRequested : Event::None;
}

void Supervisor::logConfig() const
{
    RW_LOG_INFO("uygulama       : %s", opt_.execPath.c_str());
    if (!opt_.args.empty()) {
        std::string joined;
        for (const auto &a : opt_.args) {
            if (!joined.empty())
                joined += ' ';
            joined += a;
        }
        RW_LOG_INFO("argümanlar     : %s", joined.c_str());
    }
    if (opt_.useDefaultEnv) {
        for (const auto &kv : opt_.defaultEnv())
            RW_LOG_INFO("ortam (öntanım): %s", kv.c_str());
    }
    for (const auto &kv : opt_.env)
        RW_LOG_INFO("ortam          : %s", kv.c_str());
    RW_LOG_INFO("yeniden başlat : %.1f sn bekleme, üst sınır %.1f sn, %s",
                opt_.restartDelay, opt_.maxBackoff,
                opt_.once ? "tek sefer (--once)"
                          : (opt_.maxRestarts > 0 ? "sınırlı" : "sınırsız"));
    if (!opt_.ipc)
        RW_LOG_INFO("IPC            : kapalı (--no-ipc)");
    else if (opt_.heartbeatTimeout > 0.0)
        RW_LOG_INFO("IPC            : socketpair -> uygulamada fd %d; heartbeat zaman aşımı %.1f sn",
                    ChildProcess::kChildIpcFd, opt_.heartbeatTimeout);
    else
        RW_LOG_INFO("IPC            : socketpair -> uygulamada fd %d; heartbeat denetimi kapalı",
                    ChildProcess::kChildIpcFd);
    if (!opt_.logFile.empty())
        RW_LOG_INFO("log dosyası    : %s", opt_.logFile.c_str());
}

void Supervisor::logStats() const
{
    const double up = monotonic() - supervisorStart_;
    RW_LOG_INFO("durum: supervisor %.1f sn ayakta, uygulama %s, yeniden başlatma %d, "
                "uygulama toplam %.1f sn çalıştı, son çıkış: %s",
                up,
                child_.running() ? "çalışıyor" : "çalışmıyor",
                restarts_, childUptimeTotal_, lastExit_.c_str());
    RW_LOG_INFO("durum: heartbeat toplam %lu (bu örnek %lu), donma nedeniyle öldürme %d, "
                "IPC'de atılan satır %llu",
                hbTotal_, hbCount_, watchdogKills_,
                static_cast<unsigned long long>(ipc_.droppedLines()));
}

// ---------------------------------------------------------------- IPC

void Supervisor::sendLogRecord(const LogRecord &rec)
{
    // LOG <saat> <SEVİYE> <etiket> <metin>
    ipc_.sendLine("LOG\t" + rec.time + "\t" + trimmed(logLevelName(rec.level)) + "\t"
                  + rec.tag + "\t" + rec.text);
}

void Supervisor::attachIpc()
{
    hbArmed_ = false;
    hbWarned_ = false;
    watchdogFired_ = false;
    hbCount_ = 0;
    lastHbSeq_ = -1;

    const int fd = child_.takeIpcFd();
    if (fd < 0)
        return;
    ipc_.attach(fd);

    // HELLO <sup_pid> <yeniden_başlatma> <zaman_aşımı_ms>
    char hello[96];
    snprintf(hello, sizeof hello, "HELLO\t%d\t%d\t%d", static_cast<int>(getpid()), restarts_,
             static_cast<int>(opt_.heartbeatTimeout * 1000.0));
    ipc_.sendLine(hello);

    // Log geçmişi: yeni arayüz, açılmadan önce olanları (bir önceki örneğin
    // neden öldüğü dahil) hemen görsün.
    for (const auto &rec : Logger::instance().backlog())
        sendLogRecord(rec);
}

void Supervisor::detachIpc()
{
    ipc_.close();
}

void Supervisor::serviceIpc(short revents)
{
    if (revents & (POLLIN | POLLHUP | POLLERR)) {
        const bool open = ipc_.readLines([this](const std::string &line) { onIpcLine(line); });
        if (!open) {
            // Uygulama kendi ucunu kapattı (genelde ölüyordur; reap birazdan
            // görecek). Heartbeat kurulmuşsa zaman aşımı yine işler.
            RW_LOG_DEBUG("IPC: uygulama socket ucunu kapattı");
            ipc_.close();
            return;
        }
    }
    if (ipc_.isOpen() && (revents & POLLOUT))
        ipc_.flush();
}

void Supervisor::onIpcLine(const std::string &line)
{
    // HB <sıra>
    if (line.compare(0, 3, "HB\t") == 0) {
        const long seq = strtol(line.c_str() + 3, nullptr, 10);
        const double now = monotonic();

        if (!hbArmed_) {
            hbArmed_ = true;
            if (opt_.heartbeatTimeout > 0.0)
                RW_LOG_INFO("ilk heartbeat alındı (#%ld): uygulama %.1f sn'de hazır, "
                            "watchdog kuruldu (zaman aşımı %.1f sn)",
                            seq, now - childStart_, opt_.heartbeatTimeout);
            else
                RW_LOG_INFO("ilk heartbeat alındı (#%ld): uygulama %.1f sn'de hazır",
                            seq, now - childStart_);
        } else if (hbWarned_) {
            RW_LOG_INFO("heartbeat yeniden geldi (#%ld), %.1f sn sessizlikten sonra",
                        seq, now - lastHb_);
        }

        hbWarned_ = false;
        lastHb_ = now;
        lastHbSeq_ = seq;
        ++hbCount_;
        ++hbTotal_;

        // ACK <sıra> <supervisor saati>
        ipc_.sendLine("ACK\t" + std::to_string(seq) + "\t" + clockNow());
        RW_LOG_DEBUG("heartbeat #%ld", seq);
        return;
    }

    RW_LOG_WARN("IPC: tanınmayan mesaj: '%.80s'", line.c_str());
}

void Supervisor::checkHeartbeat()
{
    if (opt_.heartbeatTimeout <= 0.0 || !hbArmed_ || watchdogFired_ || !child_.running())
        return;

    const double silent = monotonic() - lastHb_;

    if (!hbWarned_ && silent >= opt_.heartbeatTimeout / 2.0) {
        hbWarned_ = true;
        RW_LOG_WARN("heartbeat gecikiyor: %.1f sn'dir sinyal yok (son #%ld)", silent, lastHbSeq_);
    }

    if (silent >= opt_.heartbeatTimeout) {
        watchdogFired_ = true;
        ++watchdogKills_;
        RW_LOG_ERROR("heartbeat zaman aşımı: %.1f sn'dir sinyal yok (son #%ld) -> "
                     "uygulama donmuş sayılıyor, SIGKILL (pid %d)",
                     silent, lastHbSeq_, static_cast<int>(child_.pid()));
        // SIGKILL çekirdek tarafından uygulanır: donmuş, hatta SIGSTOP ile
        // durdurulmuş bir süreç bile bunu engelleyemez.
        child_.sendSignal(SIGKILL);
    }
}

int Supervisor::run()
{
    supervisorStart_ = monotonic();

    std::string error;
    if (!installSignalHandling(&error)) {
        RW_LOG_ERROR("%s", error.c_str());
        return 1;
    }

    // Her log satırı, bağlı bir uygulama varsa socket üzerinden onun
    // arayüzüne de gider.
    Logger::instance().setSink([this](const LogRecord &rec) {
        if (ipc_.isOpen())
            sendLogRecord(rec);
    });

    RW_LOG_INFO("reflexwall-supervisor başladı (pid %d)", static_cast<int>(getpid()));
    logConfig();

    int exitCode = 0;

    for (;;) {
        if (!child_.start(opt_, &error)) {
            RW_LOG_ERROR("uygulama başlatılamadı: %s", error.c_str());
            ++consecutiveFailures_;

            if (opt_.once || (opt_.maxRestarts > 0 && restarts_ >= opt_.maxRestarts)) {
                exitCode = 1;
                break;
            }
            const double delay = restartDelay();
            RW_LOG_INFO("%.1f sn sonra yeniden denenecek", delay);
            if (sleepInterruptible(delay) == Event::StopRequested)
                break;
            ++restarts_;
            continue;
        }

        childStart_ = monotonic();
        attachIpc();
        RW_LOG_INFO("uygulama çalışıyor (pid %d)%s", static_cast<int>(child_.pid()),
                    restarts_ > 0 ? " [yeniden başlatma]" : "");

        const Event ev = waitForChildExit();

        if (ev == Event::StopRequested || stopRequested_)
            break;

        if (ev == Event::RestartRequested) {
            // SIGHUP ile elle yeniden başlatma: bekleme yok.
            ++restarts_;
            continue;
        }

        if (opt_.once) {
            // Tek seferlik çalıştırmada uygulamanın sonucu dışarı yansısın:
            // betikler ve testler supervisor'ın çıkış kodundan anlayabilsin.
            exitCode = shellExitCode(lastStatus_);
            RW_LOG_INFO("--once verildi: yeniden başlatılmıyor");
            break;
        }

        if (!opt_.restartOnCleanExit && lastStatus_.isClean()) {
            RW_LOG_INFO("uygulama temiz çıktı ve --no-restart-on-clean-exit verildi: çıkılıyor");
            break;
        }

        if (opt_.maxRestarts > 0 && restarts_ >= opt_.maxRestarts) {
            RW_LOG_ERROR("yeniden başlatma sınırına ulaşıldı (%d): çıkılıyor", opt_.maxRestarts);
            exitCode = 1;
            break;
        }

        const double delay = restartDelay();
        if (consecutiveFailures_ > 1) {
            RW_LOG_WARN("uygulama üst üste %d kez açılışta çöktü; %.1f sn beklenecek",
                        consecutiveFailures_, delay);
        } else {
            RW_LOG_INFO("%.1f sn sonra yeniden başlatılacak", delay);
        }

        if (sleepInterruptible(delay) == Event::StopRequested)
            break;

        ++restarts_;
    }

    stopChild();
    logStats();
    RW_LOG_INFO("reflexwall-supervisor çıkıyor (kod %d)", exitCode);
    Logger::instance().setSink(nullptr); // Supervisor yok olmadan önce
    return exitCode;
}

} // namespace rw
