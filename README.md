# reflexwall-supervisor

Reflex Wall uygulamasını (`/usr/bin/appreflexwallApp`) başlatan, gözeten ve
çöktüğünde yeniden başlatan bağımsız gözetmen süreç.

Önceden bu işi systemd'nin `Restart=always` ayarı yapıyordu. Artık systemd
yalnızca bu süreci ayağa kaldırır; uygulamanın ömrünü buradaki döngü yönetir.

```
systemd ── reflexwall-supervisor.service
              └── reflexwall-supervisor      (gözetmen)
                    └── appreflexwallApp     (Qt arayüzü, çökerse yeniden başlatılır)
```

Qt'ye veya başka bir kütüphaneye bağımlı değildir; yalnızca POSIX kullanır.
Gözetmenin, gözettiği uygulamadan daha az şeye bağlı olması kasıtlıdır.

## Ne yapar

- Uygulamayı eski `reflexwall.service` dosyasındaki ortam değişkenleriyle
  başlatır: `QT_QPA_PLATFORM=eglfs`, `QT_IM_MODULE=qtvirtualkeyboard`,
  `LANG=tr_TR.UTF-8`.
- Uygulamanın `stdout`/`stderr` çıktısını kendi loguna `app |` etiketiyle,
  zaman damgalı olarak aktarır. Tek bir log akışında hem gözetmenin hem
  uygulamanın satırları görünür.
- Uygulama bir sinyalle ölürse (çökme) veya kendi kapanırsa yeniden başlatır.
  Varsayılan bekleme 3 sn; uygulama üst üste açılışta çöküyorsa bekleme
  katlanarak 30 sn'ye kadar çıkar, uygulama bir süre ayakta kalınca sıfırlanır.
- `SIGTERM`/`SIGINT` alınca uygulamayı önce `SIGTERM` ile düzgünce durdurur,
  5 sn içinde kapanmazsa `SIGKILL` gönderir.

## Logu canlı izleme

Servis olarak çalışırken:

```sh
journalctl -fu reflexwall-supervisor.service
```

Elle, doğrudan terminalde (önce servisi durdur):

```sh
systemctl stop reflexwall-supervisor
reflexwall-supervisor --log-level debug
```

Log dosyasına da yazdırmak (`tail -f` ile izlenebilir):

```sh
reflexwall-supervisor --log-file /var/log/reflexwall.log
```

Örnek çıktı:

```
2026-11-13 08:05:00.266 [INFO ] sup | reflexwall-supervisor başladı (pid 412)
2026-11-13 08:05:00.266 [INFO ] sup | uygulama       : /usr/bin/appreflexwallApp
2026-11-13 08:05:00.266 [INFO ] sup | ortam (öntanım): QT_QPA_PLATFORM=eglfs
2026-11-13 08:05:00.267 [INFO ] sup | uygulama çalışıyor (pid 413)
2026-11-13 08:05:00.267 [INFO ] app | reflexwall: SPI açıldı: /dev/spidev0.0 @ 500 kHz
2026-11-13 08:05:31.355 [ERROR] sup | uygulama çöktü: Segmentation fault (11) sinyali ile öldü (çalışma süresi 31.1 sn)
2026-11-13 08:05:31.355 [INFO ] sup | 3.0 sn sonra yeniden başlatılacak
2026-11-13 08:05:34.356 [INFO ] sup | uygulama çalışıyor (pid 455) [yeniden başlatma]
```

## Sinyaller

| Sinyal | Etki |
|---|---|
| `SIGTERM`, `SIGINT` | Uygulamayı durdurup temiz çık |
| `SIGHUP` | Uygulamayı hemen yeniden başlat (bekleme yok) |
| `SIGUSR1` | Çalışma istatistiklerini logla |

Örnek: arayüzü yeniden başlatmak için `systemctl kill -s HUP reflexwall-supervisor`

## Seçenekler

Tümü için `reflexwall-supervisor --help`. Sık kullanılanlar:

| Seçenek | Varsayılan | Açıklama |
|---|---|---|
| `--exec <yol>` | `/usr/bin/appreflexwallApp` | Çalıştırılacak uygulama |
| `--env KEY=VALUE` | – | Uygulamanın ortamına ekler/değiştirir |
| `--restart-delay <sn>` | 3 | İki deneme arası bekleme |
| `--max-backoff <sn>` | 30 | Katlanan beklemenin üst sınırı |
| `--startup-grace <sn>` | 10 | Bu süreden önce ölen süreç "açılışta çöktü" sayılır |
| `--max-restarts <n>` | 0 (sınırsız) | Yeniden başlatma sınırı |
| `--once` | – | Hiç yeniden başlatma (test için) |
| `--heartbeat-timeout <sn>` | 5 | İlk heartbeat'ten sonra bu kadar sessizlik = donmuş; 0 = kapalı |
| `--no-ipc` | – | socketpair açma (heartbeat ve arayüz logu da kapanır) |
| `--log-level <seviye>` | info | `debug｜info｜warn｜error` |
| `--log-file <yol>` | – | Logu ayrıca dosyaya ekler |

## Çökme davranışını denemek

```sh
# Uygulamayı dışarıdan öldür; supervisor 3 sn içinde yeniden başlatmalı
pkill -SEGV appreflexwallApp
journalctl -fu reflexwall-supervisor
```

## IPC / heartbeat

`waitpid()` yalnızca **ölen** süreci görür. Donmuş ama yaşayan bir uygulamayı
(GUI thread'i kilitlenmiş, `kill -STOP` yemiş) yakalamak için heartbeat var.

**Mekanizma: `socketpair(AF_UNIX, SOCK_STREAM)`.** fork'tan önce açılır; bir ucu
supervisor'da kalır, diğeri çocukta `dup2` ile **fd 3**'e taşınır ve exec'ten
sağ çıkar (stdout pipe'ı ile aynı miras mantığı). Uygulama numarayı
`REFLEXWALL_IPC_FD=3` ortam değişkeninden öğrenir. Pipe yerine socketpair
seçildi çünkü kanal çift yönlü: tek fd ile hem heartbeat gelir hem ACK/log gider.

```
systemd ── supervisor ──fork/exec──► appreflexwallApp
              ▲  pipe  (stdout/stderr) ───┘        app → sup   tek yönlü
              ▲▼ socketpair (fd 3)                 app ⇄ sup   çift yönlü
```

Protokol satır tabanlı, alanlar sekmeyle ayrılır:

| Yön | Mesaj | Anlamı |
|---|---|---|
| app → sup | `HB <sıra>` | Saniyede bir, **GUI thread'inden** |
| sup → app | `HELLO <sup_pid> <yeniden_başlatma> <zaman_aşımı_ms>` | Bağlantı kurulunca |
| sup → app | `ACK <sıra> <saat>` | Her HB'ye cevap; arayüz RTT hesaplar |
| sup → app | `LOG <saat> <seviye> <etiket> <metin>` | Her log satırı; açılışta son 60 satır |

Kurallar:

- Watchdog **ilk heartbeat'ten sonra** kurulur: Qt'nin açılması yavaş olsa da
  uygulama açılırken öldürülmez. IPC kullanmayan bir programda (`--exec /bin/sleep`)
  hiç kurulmaz.
- `--heartbeat-timeout`'un yarısında uyarı, tamamında `SIGKILL`. SIGTERM değil,
  çünkü donmuş süreç kendi SIGTERM işleyicisini çalıştıramaz; SIGKILL'i çekirdek
  uygular.
- Socket'e yazma **bloklamaz** (her iki tarafta da `O_NONBLOCK`). Donmuş uygulama
  okumayı bırakınca socket tamponu dolar; bloklayan bir `write()` supervisor'ı da
  dondururdu ve öldürecek kimse kalmazdı.
- Heartbeat **GUI thread'inden** gönderilir. Ayrı bir thread'den gönderilseydi
  arayüz donduğunda da "yaşıyorum" demeye devam ederdi.

Elle deneme: `kill -STOP $(pidof appreflexwallApp)` ya da arayüzdeki
**"TEST: arayüzü 8 sn dondur"** düğmesi (GUI thread'ini gerçekten kilitler).

## Derleme

Yocto içinde:

```sh
bitbake reflexwall-supervisor
```

Geliştirme makinesinde:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
./build/reflexwall-supervisor --exec /bin/echo --once
```
