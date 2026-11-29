# FIFO Tabanlı Çift Yönlü Konsol Sohbet Uygulaması

**Ders:** İşletim Sistemleri – Ödev
**Öğrenci No:** 241213053
**Ad Soyad:** Batuhan Ünlüler

İki terminal (iki proses) arasında, POSIX FIFO'lar (named pipe) üzerinden çift yönlü
mesajlaşan bir Linux konsol uygulamasıdır. Uygulama C11 ile yazılmıştır ve POSIX
thread'leri (pthread) kullanır. Prosesler `A` ve `B` rolleriyle başlatılır:

```
./sohbet A      # birinci terminal
./sohbet B      # ikinci terminal
```

Kullanıcı yazı yazmadan beklerken bile karşı taraftan gelen mesajlar anında ekrana yansır.

## Gereksinimler

- Linux (Ubuntu 24.04 üzerinde denendi)
- `gcc` (C11 destekli), `make`
- `make zip` için `zip` (`sudo apt-get install zip`)
- Docker bonusu için: Docker Engine ve Docker Compose v2

## Dosya Listesi

| Dosya | Açıklama |
|---|---|
| `sohbet.c` | `main`, konsol / haberleşme / ekran thread fonksiyonları |
| `kuyruk.c`, `kuyruk.h` | Thread-safe olay kuyruğu (mutex + condition variable, isteğe bağlı uyandırma pipe'ı) |
| `Makefile` | `all`, `clean`, `zip` hedefleri |
| `Dockerfile` | Çok aşamalı imaj (derleme + çalışma) |
| `docker-compose.yml` | `a` ve `b` servisleri, ortak `fifo` volume'ü |
| `.dockerignore` | İmaj bağlamından hariç tutulan dosyalar |
| `tests/test.sh` | Otomatik test betiği (ZIP'e dahildir) |

## Mimari

Her proseste main thread'e **ek olarak tam üç thread** çalışır:

| Thread | Görevi |
|---|---|
| Konsol giriş thread'i | `poll(stdin, durdurma-pipe'ı)` + `read()` ile kendi satır tamponunu oluşturur; satırı giden kuyruğa koyar. |
| Haberleşme thread'i | Tek bir `poll` döngüsüyle: giden mesajları FIFO'ya yazar **ve** karşı tarafın FIFO'sundan gelen mesajları okur. |
| Ekran thread'i | `stdout`'a yazan **tek** thread'dir: gelen mesajlar, sistem bildirimleri, `/stats` çıktısı ve prompt. |

Main thread, thread'leri oluşturmadan önce `SIGINT`, `SIGTERM` ve `SIGUSR1` sinyallerini
`pthread_sigmask` ile bloklar (thread'ler maskeyi miras alır) ve `sigwait` ile bekler.
`/quit` veya Ctrl+D durumunda konsol thread'i `kill(getpid(), SIGUSR1)` ile main'i uyandırır.
Main kapanışı başlatır, üç thread'i `join` eder, dosya tanımlayıcılarını kapatır ve
kuyrukları serbest bırakır (çıkış kodu 0).

```
                         +-----------------------------+
   stdin  ------------>  |  Konsol thread'i            |
                         +-------------+---------------+
                                       | mesaj (giden kuyruk + uyandırma pipe'ı)
                                       v
 sohbet_B_to_A (okuma) <-+-----------------------------+-> sohbet_A_to_B (yazma)
      [A prosesi için]   |  Haberleşme thread'i (poll) |
                         +-------------+---------------+
                                       | gelen mesaj / sistem bildirimi (ekran kuyruğu)
                                       v
   stdout <------------  +-----------------------------+
                         |  Ekran thread'i (tek yazıcı)|
                         +-----------------------------+
   (konsol thread'i ayrıca STATS / PROMPT / QUIT olaylarını ekran kuyruğuna yollar)
```

### Kuyruklar

- **Giden kuyruk:** konsol → haberleşme. Her eklemede bir uyandırma pipe'ına 1 bayt yazılır;
  haberleşme thread'i `poll` ile FIFO'yu ve kuyruğu aynı anda bekleyebilir.
- **Ekran kuyruğu:** haberleşme ve konsol → ekran. Olay tipleri: gelen mesaj, sistem bildirimi
  (katıldı / ayrıldı / uyarı), `STATS`, `PROMPT`, `QUIT`.

Kuyruklar `pthread_mutex_t` + `pthread_cond_t` ile korunur; kapanışta `broadcast` yapılır.
Gönderilen/alınan sayaçları `_Atomic unsigned long` türündedir.

### FIFO yolları

Dizin `SOHBET_FIFO_DIR` ortam değişkeninden alınır; tanımlı değilse `/tmp` kullanılır.

- `<dizin>/sohbet_A_to_B` : A yazar, B okur
- `<dizin>/sohbet_B_to_A` : B yazar, A okur

FIFO'lar `mkfifo(0666)` ile oluşturulur (`umask` etkisi geçerlidir); dosya zaten varsa hata
sayılmaz, ancak FIFO değilse hata verilir. FIFO'lar çıkışta **silinmez** (karşı taraf kullanıyor
olabilir); `make clean` ile silinir.

### Mesaj çerçeveleme

Her mesaj tek satırdır ve `\n` ile sonlanır. Alıcı gelen baytları bir tamponda biriktirir ve
`\n` ile böler; parçalı okumalar doğru birleştirilir. Mesaj + `\n` toplamı en fazla 1024 bayttır
(`PIPE_BUF` = 4096'dan küçük), dolayısıyla FIFO yazımı atomiktir. `/stats` ve `/quit` mesaj
sayılmaz ve karşıya gönderilmez; boş satırlar gönderilmez.

### Bağlantı kopma ve yeniden bağlanma

- Okuma FIFO'su `O_RDONLY|O_NONBLOCK` ile açılır; hiçbir zaman bloklanmaz.
- Yazma FIFO'su `O_WRONLY|O_NONBLOCK` ile açılır. Karşı taraf okumuyorsa `ENXIO` döner; bu durumda
  mesajlar bekleyen listesinde tutulur, bir kez `[B henüz bağlı değil, mesaj bağlantı kurulunca
  gönderilecek]` uyarısı gösterilir ve periyodik olarak (250 ms) yeniden denenir.
- **Katıldı bildirimi:** yazma FIFO'su başarıyla açıldığında (karşı tarafın okuma ucu açık olduğunda)
  `[B sohbete katıldı]` gösterilir. Okuma FIFO'sunda "yazan geldi" bilgisi veri gelmeden
  alınamadığı için yanlış pozitif üretmeyen bu yöntem seçilmiştir.
- **Ayrıldı bildirimi:** okuma FIFO'sunda EOF/`POLLHUP` oluştuğunda (veya yazarken `EPIPE` alındığında)
  `[B sohbetten ayrıldı]` gösterilir; yazma ucu kapatılır ve okuma FIFO'su kapatılıp **yeniden açılır**
  (aksi hâlde Linux'ta `poll` sürekli `POLLHUP` döner ve CPU %100 olur). Uygulama kapanmaz; karşı taraf
  tekrar açılırsa sohbet kaldığı yerden devam eder.
- `SIGPIPE` yok sayılır; kopuk FIFO'ya yazım `EPIPE` olarak ele alınır, mesaj bekletilir.
- Yazma sırasında `EAGAIN` alınırsa mesaj kaybolmaz, kısa süre sonra yeniden denenir.
- Gönderilen sayacı yalnızca FIFO'ya gerçekten yazılan mesajlarda artar.

### Kapanış

Kapanışta gönderilemeyen (karşı taraf yokken bekleyen) mesaj varsa stderr'e
`[uyarı] N mesaj karşı tarafa iletilemedi` yazılır. Sinyalle (SIGINT/SIGTERM/SIGHUP) kapanışta ekran
kuyruğunda kalan mesaj/bildirimler basılmadan atılır (stdout tıkalıyken kapanış takılmasın diye);
`/quit` ve Ctrl+D'de kalan çıktı normal basılır.

`/stats`, giden kuyruktan geçer: haberleşme thread'i o ana kadar alınan mesajlardan yazılabilenleri
yazdıktan sonra sayaçları gösterir (karşı taraf yoksa bekleyen mesajlar `/stats`'ı geciktirmez).

`kapat()` fonksiyonu: atomik bayrağı set eder, durdurma pipe'ına yazar ve kuyruklarda `broadcast` yapar.
Haberleşme thread'i kapanırken bekleyen giden mesajları (bağlıysa) bir kez göndermeyi dener.
`SIGINT` / `SIGTERM` (Docker'da PID 1 olarak da) aynı yolla temiz kapanış sağlar.

## Derleme

```
make          # derler (uyarı vermez)
make clean    # ikili dosya, .o, zip ve /tmp (veya SOHBET_FIFO_DIR) altındaki sohbet FIFO'larını siler
make zip      # 241213053_IsletimSistemleri_Odev.zip oluşturur
```

Derleme bayrakları: `-Wall -Wextra -Wpedantic -std=c11 -O2 -pthread -D_POSIX_C_SOURCE=200809L`.
`make zip`, `zip` komutu yoksa hata mesajı verir. ZIP içinde dosyalar
`241213053_IsletimSistemleri_Odev/` klasörü altındadır.

## Çalıştırma

İki ayrı terminal açın:

```
# Terminal 1                 # Terminal 2
$ ./sohbet A                 $ ./sohbet B
```

**Tek örnek kilidi:** Aynı rolden ikinci bir proses başlatılamaz. FIFO dizininde
`sohbet_<ROL>.lock` dosyası üzerinde `flock(LOCK_EX|LOCK_NB)` alınır; alınamazsa
`Hata: A rolü zaten çalışıyor` yazılır ve program 1 koduyla çıkar. Kilit proses ölünce otomatik
bırakılır (Docker'da konteyner yeniden başlarken de sorun çıkmaz). `make clean` kilit dosyalarını siler.

Hangi prosesin önce başlatıldığı önemli değildir. Diğer taraf henüz yoksa mesajlar bekletilir ve
karşı taraf bağlandığında sırayla iletilir.

### Komutlar

| Giriş | Etki |
|---|---|
| `/stats` | `Gönderilen=N  Alınan=M` (iki boşluk) yazar |
| `/quit` | Prosesi temiz biçimde kapatır |
| Ctrl+D (EOF) | `/quit` ile aynı |
| Ctrl+C / `SIGTERM` / `SIGHUP` | Temiz kapanış |
| boş satır | Gönderilmez, sadece prompt yeniden basılır |

### Örnek oturum

```
Terminal A                 Terminal B
$ ./sohbet A               $ ./sohbet B
A> Merhaba B               [A] Merhaba B
[B] Merhaba A              B> Merhaba A
A> /stats                  B> /stats
Gönderilen=1  Alınan=1     Gönderilen=1  Alınan=1
A> /quit                   B> /quit
```

Karşı taraf ayrılırsa/yeniden katılırsa şöyle görünür:

```
[B sohbetten ayrıldı]
A> Selam
[B henüz bağlı değil, mesaj bağlantı kurulunca gönderilecek]
A>
[B sohbete katıldı]
A>
```

(Bildirim kendi satırında görünür, prompt alt satırda yeniden basılır.)

## Testler

`tests/test.sh` iki prosesi pipe ile besleyerek şu senaryoları denetler: temel çift yönlü mesajlaşma ve
`/stats` sayaçları, B'nin önce / A'nın sonra açılması, bir tarafın çıkıp tekrar girmesi
(ayrıldı/katıldı bildirimi ve mesajların devamı), karşı taraf yokken gönderilen mesajın bağlanınca
iletilmesi, `SIGTERM`/`SIGINT` ile temiz çıkış, Ctrl+D, boş/uzun/CRLF satırlar ve karşı taraf
ayrıldıktan sonra boşta CPU kullanımı (~0), `SIGHUP` ile çıkış, aynı rolün ikinci kez başlatılamaması ve
`/stats` sayaç doğruluğu (20 mesaj + `/stats` tek yazımda, 50 tur).

```
make && tests/test.sh
```

(Yaklaşık 1,5 dakika sürer; her senaryo kendi geçici FIFO dizinini kullanır.)

## Docker (bonus)

```
docker compose up -d --build
```

Ardından iki ayrı terminalde:

```
docker attach sohbet_a
docker attach sohbet_b
```

- Attach sonrası prompt görünmezse **Enter**'a basın (prompt daha önce basılmıştır).
- Konteynerden durdurmadan ayrılmak için **Ctrl+P, Ctrl+Q** tuşlarına basın.
- `/quit` yazmak ilgili konteyneri durdurur (diğeri çalışmaya devam eder; yeniden başlatmak için
  `docker compose start a` / `docker compose start b`, ardından tekrar `docker attach ...`).
- Temizlik: `docker compose down -v` (konteynerleri ve `fifo` volume'ünü siler).

İki servis aynı imajı kullanır (`sohbet:latest`, yalnızca bir kez build edilir); FIFO'lar ortak
`fifo` volume'ünde (`/fifo`, `SOHBET_FIFO_DIR=/fifo`) bulunur. `init: true` ile PID 1 sorunu
çözülür; program zaten `SIGTERM`'e temiz yanıt verir.

## Bilinen Sınırlamalar

- Siz bir şey yazarken karşıdan mesaj gelirse terminal satırı silinip mesaj yazılır ve prompt yeniden
  basılır; yarım yazdığınız metin görsel olarak kaybolur (tampon terminalde durur, yazmaya devam edip
  Enter'a basarsanız satır gönderilir).
- En fazla mesaj uzunluğu 1023 bayttır; daha uzun satırlar birden fazla mesaja bölünür (UTF-8 karakterleri
  ortadan bölünmez). Alıcı tarafta tek satır en fazla 8192 bayt kabul edilir.
- Mesajdaki kontrol karakterleri (ESC dahil) güvenlik için alıcı tarafta `?` ile değiştirilir.
- Bilinmeyen `/komut` girişleri normal mesaj olarak gönderilir.
- Karşı taraf, okunmamış veri varken ölürse bu veriler kaybolur (FIFO'nun doğası).
- İki prosesin aynı kullanıcı/izinle aynı FIFO dizinine erişebilmesi gerekir.
- Ayrıldı bildirimi, karşı tarafın yazma ucu açıkken kapanmasına dayanır; karşı taraf bağlandıktan
  hemen sonra (yazma ucunu açamadan) kapanırsa bildirim, ilk yazma denemesinde (`EPIPE`) gelir.
