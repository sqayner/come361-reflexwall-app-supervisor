#pragma once

#include <string>
#include <vector>

#include "logger.h"

namespace rw {

// Supervisor'ın çalışma ayarları. Tamamı komut satırından verilir; varsayılanlar
// eski reflexwall.service dosyasındaki değerlerle aynıdır, yani parametresiz
// çalıştırıldığında servisin yaptığı işi birebir yapar.
struct Options {
    // Gözetilecek uygulama ve argümanları.
    std::string execPath = "/usr/bin/appreflexwallApp";
    std::vector<std::string> args;

    // Çocuk sürece eklenecek KEY=VALUE çiftleri. Varsayılanlar eski servis
    // dosyasının Environment= satırlarıdır.
    std::vector<std::string> env;
    bool useDefaultEnv = true;

    // Yeniden başlatma politikası.
    double restartDelay = 3.0;   // eski servisteki RestartSec=3
    double maxBackoff = 30.0;    // üst üste çöküşlerde bekleme buraya kadar büyür
    double startupGrace = 10.0;  // bu süreden önce ölen süreç "açılışta çöktü" sayılır
    int maxRestarts = 0;         // 0 = sınırsız
    bool restartOnCleanExit = true; // eski servisteki Restart=always
    bool once = false;           // yeniden başlatma yok: tek sefer çalıştır (test için)

    // Durdurma: SIGTERM'den sonra bu kadar saniye beklenir, sonra SIGKILL.
    double stopTimeout = 5.0;

    // IPC: uygulamaya fork'tan önce açılan socketpair'in bir ucu fd 3 olarak
    // verilir (REFLEXWALL_IPC_FD=3). Heartbeat ve arayüze log akışı buradan.
    bool ipc = true;

    // Heartbeat zaman aşımı: uygulama ilk heartbeat'ini gönderdikten sonra bu
    // kadar saniye sessiz kalırsa donmuş sayılır ve öldürülür. 0 = kapalı.
    // waitpid() yalnızca ÖLEN süreci görür; donmuş ama yaşayan süreci ancak
    // heartbeat yakalar.
    double heartbeatTimeout = 5.0;

    // Loglama.
    std::string logFile;
    LogLevel logLevel = LogLevel::Info;
    bool logChildOutput = true;

    std::vector<std::string> defaultEnv() const;

    bool showHelp = false;
    bool showVersion = false;
};

// Komut satırını ayrıştırır. Hata durumunda false döner ve *error dolar.
bool parseOptions(int argc, char **argv, Options *out, std::string *error);

void printUsage(FILE *out, const char *argv0);

} // namespace rw
