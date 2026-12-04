#pragma once

#include "childprocess.h"
#include "ipcchannel.h"
#include "logger.h"
#include "options.h"

namespace rw {

// Uygulamayı başlatan, gözeten ve gerektiğinde yeniden başlatan ana döngü.
//
// Yaptığı iş özetle:
//   * uygulamayı eski systemd servisindeki ortam değişkenleriyle başlatır,
//   * uygulamanın stdout/stderr çıktısını kendi loguna aktarır,
//   * uygulama çökerse (sinyal) veya kendi kapanırsa (çıkış kodu) yeniden
//     başlatır; üst üste açılışta çöküyorsa bekleme süresini katlar,
//   * SIGTERM/SIGINT alınca uygulamayı düzgünce durdurup çıkar.
//
// Sinyal işleme self-pipe tekniği ile yapılır: işleyici yalnızca pipe'a bir
// bayt yazar, gerçek iş ana döngüde yapılır.
//
// IPC / heartbeat: uygulamayla bir socketpair üzerinden konuşulur (bkz.
// ipcchannel.h). Uygulama saniyede bir "HB" gönderir, supervisor "ACK" ile
// cevaplar ve kendi log satırlarını "LOG" olarak uygulamanın arayüzüne iletir.
//
// waitpid() yalnızca ÖLEN süreci görür. Donmuş ama yaşayan bir uygulamayı
// (GUI thread'i kilitlenmiş, kill -STOP yemiş...) ancak heartbeat yakalar:
// ilk heartbeat geldikten sonra --heartbeat-timeout kadar sessizlik olursa
// uygulama donmuş sayılır ve SIGKILL ile öldürülür; sonrası normal çökme gibi
// yeniden başlatmadır. SIGTERM değil SIGKILL, çünkü donmuş bir süreç kendi
// SIGTERM işleyicisini çalıştıramaz.
class Supervisor {
public:
    explicit Supervisor(const Options &opt);

    // Döngüyü çalıştırır. Süreç çıkış kodunu döner.
    int run();

private:
    enum class Event { None, ChildExited, StopRequested, RestartRequested };

    bool installSignalHandling(std::string *error);

    // Çocuk ölene veya bir sinyal gelene kadar bekler. Çıktıyı loglamaya ve
    // sinyalleri işlemeye devam eder.
    Event waitForChildExit();

    // Verilen süre kadar bekler; sinyal gelirse erken döner.
    Event sleepInterruptible(double seconds);

    // Gelen sinyalleri (self-pipe'tan) okur ve ilk anlamlı olayı döner.
    Event processPendingSignals();

    // Uygulamaya SIGTERM yollar, --stop-timeout kadar bekler, gerekirse
    // SIGKILL ile bitirir.
    void stopChild();

    double restartDelay() const;
    void logStats() const;
    void logConfig() const;

    // IPC: yeni çocuğun socket ucunu bağlar, HELLO ve log geçmişini gönderir.
    void attachIpc();
    void detachIpc();
    void serviceIpc(short revents);
    void onIpcLine(const std::string &line);
    void sendLogRecord(const LogRecord &rec);

    // Heartbeat zaman aşımını denetler; gerekirse uygulamayı öldürür.
    void checkHeartbeat();

    const Options &opt_;
    ChildProcess child_;

    bool stopRequested_ = false;
    int stopSignal_ = 0;

    int restarts_ = 0;
    int consecutiveFailures_ = 0;

    double supervisorStart_ = 0.0;
    double childStart_ = 0.0;
    double childUptimeTotal_ = 0.0;
    double lastChildUptime_ = 0.0;
    ExitStatus lastStatus_;
    std::string lastExit_ = "-";

    // IPC / heartbeat durumu (her yeni çocukta sıfırlanır)
    IpcChannel ipc_;
    bool hbArmed_ = false;      // ilk heartbeat geldi mi
    bool hbWarned_ = false;     // gecikme uyarısı bu sessizlikte verildi mi
    bool watchdogFired_ = false;
    double lastHb_ = 0.0;
    long lastHbSeq_ = -1;
    unsigned long hbCount_ = 0; // bu örnekten gelen heartbeat
    unsigned long hbTotal_ = 0; // tüm örneklerden
    int watchdogKills_ = 0;
};

} // namespace rw
