#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace rw {

// Supervisor ile uygulama arasındaki çift yönlü kanal: socketpair(AF_UNIX)'in
// supervisor tarafındaki ucu.
//
// Protokol satır tabanlıdır, her mesaj '\n' ile biter, alanlar sekmeyle
// ayrılır. Metin seçildi çünkü `strace` veya bir hata ayıklama çıktısında
// gözle okunabiliyor; mesaj hızı saniyede birkaç satır, verim önemli değil.
//
//   uygulama -> supervisor   HB     <sıra>
//   supervisor -> uygulama   HELLO  <sup_pid> <yeniden_başlatma> <zaman_aşımı_ms>
//                            ACK    <sıra> <SS:DD:ss.mmm>
//                            LOG    <SS:DD:ss.mmm> <SEVİYE> <etiket> <metin>
//
// Okuma da yazma da BLOKLAMAZ. Bu bir tercih değil zorunluluk: uygulama
// donduğunda okumayı bırakır, socket tamponu dolar; bloklayan bir write()
// supervisor'ı da dondururdu ve donmuş uygulamayı öldürecek kimse kalmazdı.
// Bu yüzden giden veri bir tamponda bekler, tampon dolarsa yeni satırlar atılır.
class IpcChannel {
public:
    ~IpcChannel();

    // fd'nin sahipliğini alır ve O_NONBLOCK yapar.
    void attach(int fd);
    void close();

    bool isOpen() const { return fd_ >= 0; }
    int fd() const { return fd_; }

    // Gönderilmeyi bekleyen veri var mı? Varsa poll'de POLLOUT istenir.
    bool wantsWrite() const { return !out_.empty(); }

    // Hazır veriyi okur, her tam satır için onLine'ı çağırır.
    // Karşı uç kapandıysa (EOF) veya hata olduysa false döner.
    bool readLines(const std::function<void(const std::string &)> &onLine);

    // Satırı kuyruğa ekler ('\n' eklenir) ve hemen göndermeyi dener.
    void sendLine(const std::string &line);

    // Kuyruktaki veriyi socket'in kabul ettiği kadar gönderir.
    void flush();

    uint64_t droppedLines() const { return dropped_; }

private:
    int fd_ = -1;
    std::string in_;
    std::string out_;
    uint64_t dropped_ = 0;
};

} // namespace rw
