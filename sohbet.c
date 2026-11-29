/*
 * sohbet.c - FIFO tabanlı, çift yönlü konsol sohbet uygulaması.
 *
 * Kullanım: ./sohbet A   veya   ./sohbet B
 *
 * Mimari (main thread'e ek olarak tam üç thread):
 *   - konsol_thread     : stdin'den satır okur, mesajı giden kuyruğa koyar.
 *   - haberlesme_thread : giden mesajları FIFO'ya yazar, karşı tarafın
 *                         FIFO'sundan gelen mesajları okur.
 *   - ekran_thread      : stdout'a yazan TEK thread (gelen mesajlar, sistem
 *                         bildirimleri, /stats çıktısı, prompt).
 *   - main thread       : sinyalleri bekler (sigwait), kapanışı yönetir.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE   /* flock() için */
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "kuyruk.h"

/* Bir mesajın en fazla bayt uzunluğu ('\n' hariç). Mesaj + '\n' PIPE_BUF'tan
 * (>= 512, Linux'ta 4096) küçük olduğundan FIFO yazımı atomiktir. */
#define MAX_MESAJ 1023
/* Gelen veri tamponu; satır sonu gelmezse bu boyutta zorla bölünür. */
#define GELEN_TAMPON 8192
#define YOL_UZUNLUK 512

/* ---------------------------------------------------------------- */
/* Genel durum                                                       */
/* ---------------------------------------------------------------- */
static char rol;    /* 'A' veya 'B' (bu proses)    */
static char karsi;  /* karşı tarafın rolü          */
static char yol_yaz[YOL_UZUNLUK]; /* bu prosesin yazdığı FIFO  */
static char yol_oku[YOL_UZUNLUK]; /* bu prosesin okuduğu FIFO  */

static kuyruk_t *giden_k;  /* konsol -> haberleşme                       */
static kuyruk_t *ekran_k;  /* haberleşme + konsol -> ekran               */

static _Atomic unsigned long gonderilen_sayi;
static _Atomic unsigned long alinan_sayi;

static atomic_int kapanis_bayragi;   /* 0: çalışıyor, 1: kapanış başladı */
static int durdur_pipe[2] = { -1, -1 };
static atomic_int sinyal_kapanisi; /* 1: SIGINT/SIGTERM/SIGHUP ile kapanış (bekleyen çıktı atılır) */
static int ekran_tty;      /* stdout bir terminal mi? (ekran thread'i kullanır) */

/* ---------------------------------------------------------------- */
/* Kapanış                                                           */
/* ---------------------------------------------------------------- */

/* Global kapanış fonksiyonu: bayrağı set eder, durdurma pipe'ına yazar,
 * kuyrukları kapatıp bekleyenleri uyandırır. Birden çok kez çağrılabilir. */
static void kapat(void)
{
    if (atomic_exchange(&kapanis_bayragi, 1) != 0) {
        return;
    }
    if (durdur_pipe[1] != -1) {
        ssize_t r;
        do {
            r = write(durdur_pipe[1], "x", 1);
        } while (r == -1 && errno == EINTR);
        /* EAGAIN: pipe dolu olamaz (tek bayt yazılır); yok sayılır. */
    }
    if (giden_k != NULL) {
        kuyruk_kapat(giden_k);
    }
    if (ekran_k != NULL) {
        kuyruk_kapat(ekran_k);
    }
}

/* Thread'lerden kapanış istemek için: kapat() + main'i sigwait'ten uyandır. */
static void cikis_iste(void)
{
    kapat();
    if (kill(getpid(), SIGUSR1) == -1) {
        perror("kill");
    }
}

static int kapaniyor(void)
{
    return atomic_load(&kapanis_bayragi) != 0;
}

/* ---------------------------------------------------------------- */
/* Yardımcılar                                                       */
/* ---------------------------------------------------------------- */

/* Ekrana sistem bildirimi gönderir (printf biçimli). */
static void bildir(const char *bicim, ...)
{
    char tampon[256];
    va_list ap;
    va_start(ap, bicim);
    vsnprintf(tampon, sizeof tampon, bicim, ap);
    va_end(ap);
    kuyruk_ekle(ekran_k, OLAY_SISTEM, tampon);
}

/* fd'yi exec'te kapanan yapar (hata olursa yok sayılır, kritik değil). */
static void cloexec(int fd)
{
    int f = fcntl(fd, F_GETFD);
    if (f != -1) {
        (void)fcntl(fd, F_SETFD, f | FD_CLOEXEC);
    }
}

/* Bloklamayan pipe çifti açar. */
static int boru_ac(int p[2])
{
    if (pipe(p) == -1) {
        perror("pipe");
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(p[i], F_GETFL);
        if (fl == -1 || fcntl(p[i], F_SETFL, fl | O_NONBLOCK) == -1) {
            perror("fcntl");
            close(p[0]);
            close(p[1]);
            return -1;
        }
        cloexec(p[i]);
    }
    return 0;
}

/* FIFO yolunu oluşturur; zaten varsa FIFO olduğunu doğrular. */
static int fifo_hazirla(const char *yol)
{
    if (mkfifo(yol, 0666) == -1) {
        if (errno != EEXIST) {
            fprintf(stderr, "mkfifo(%s): %s\n", yol, strerror(errno));
            return -1;
        }
        struct stat st;
        if (stat(yol, &st) == -1) {
            fprintf(stderr, "stat(%s): %s\n", yol, strerror(errno));
            return -1;
        }
        if (!S_ISFIFO(st.st_mode)) {
            fprintf(stderr, "Hata: %s mevcut ama bir FIFO değil.\n", yol);
            return -1;
        }
    }
    return 0;
}

/* Giriş/çıkış metnini boşluklardan arındırılmış [bas, son) aralığı olarak verir. */
static void kirp(const char *s, size_t n, const char **bas, const char **son)
{
    const char *b = s;
    const char *e = s + n;
    while (b < e && (*b == ' ' || *b == '\t')) {
        b++;
    }
    while (e > b && (e[-1] == ' ' || e[-1] == '\t')) {
        e--;
    }
    *bas = b;
    *son = e;
}

static int komut_mu(const char *b, const char *e, const char *komut)
{
    size_t kl = strlen(komut);
    return (size_t)(e - b) == kl && memcmp(b, komut, kl) == 0;
}

/* ---------------------------------------------------------------- */
/* Konsol giriş thread'i                                             */
/* ---------------------------------------------------------------- */

/* Tek bir tam satırı işler. /quit ise 1 döner. */
static int satir_isle(const char *s, size_t n)
{
    const char *b, *e;
    kirp(s, n, &b, &e);

    if (b == e) {                       /* boş satır: sadece prompt */
        kuyruk_ekle(ekran_k, OLAY_PROMPT, NULL);
        return 0;
    }
    if (komut_mu(b, e, "/quit")) {
        return 1;
    }
    if (komut_mu(b, e, "/stats")) {
        /* /stats giden kuyruktan geçer: haberleşme thread'i önceki mesajları
         * yazdıktan sonra STATS ve PROMPT olaylarını ekran kuyruğuna koyar. */
        kuyruk_ekle(giden_k, OLAY_STATS, NULL);
        return 0;
    }
    char tmp[MAX_MESAJ + 1];
    memcpy(tmp, s, n);                  /* n <= MAX_MESAJ garanti */
    tmp[n] = '\0';
    kuyruk_ekle(giden_k, OLAY_MESAJ, tmp);
    kuyruk_ekle(ekran_k, OLAY_PROMPT, NULL);
    return 0;
}

/* Satır tamponu dolduğunda (satır sonu gelmeden) parçayı mesaj olarak yollar. */
static void parca_gonder(const char *s, size_t n)
{
    const char *b, *e;
    kirp(s, n, &b, &e);
    if (b == e) {
        return;
    }
    char tmp[MAX_MESAJ + 1];
    memcpy(tmp, s, n);
    tmp[n] = '\0';
    kuyruk_ekle(giden_k, OLAY_MESAJ, tmp);
}

static void *konsol_thread(void *arg)
{
    (void)arg;
    char satir[MAX_MESAJ];
    size_t uz = 0;
    char oku[512];
    int eof = 0;
    int quit = 0;
    struct pollfd pf[2];

    pf[0].fd = STDIN_FILENO;
    pf[0].events = POLLIN;
    pf[1].fd = durdur_pipe[0];
    pf[1].events = POLLIN;

    while (!eof && !quit) {
        pf[0].revents = 0;
        pf[1].revents = 0;
        int r = poll(pf, 2, -1);
        if (r == -1) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll(konsol)");
            eof = 1;
            break;
        }
        if (pf[1].revents != 0) {
            return NULL;                /* kapanış başka yerden başlatıldı */
        }
        if (pf[0].revents == 0) {
            continue;
        }
        ssize_t n = read(STDIN_FILENO, oku, sizeof oku);
        if (n == -1) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            perror("read(stdin)");
            eof = 1;
            break;
        }
        if (n == 0) {
            eof = 1;
            break;
        }
        for (ssize_t i = 0; i < n && !quit; i++) {
            unsigned char c = (unsigned char)oku[i];
            if (c == '\n') {
                if (satir_isle(satir, uz)) {
                    quit = 1;
                }
                uz = 0;
            } else if (c == '\r' || c == '\0') {
                continue;               /* \r\n temizliği, NUL yok sayılır */
            } else {
                if (uz == MAX_MESAJ) {
                    /* Tampon doldu: UTF-8 karakterini ortadan bölme. */
                    size_t kes = uz;
                    if ((c & 0xC0) == 0x80) {
                        size_t j = uz;
                        while (j > 0 && ((unsigned char)satir[j - 1] & 0xC0) == 0x80) {
                            j--;
                        }
                        if (j > 1) {
                            kes = j - 1;   /* başlangıç baytından önce kes */
                        }
                    }
                    parca_gonder(satir, kes);
                    memmove(satir, satir + kes, uz - kes);
                    uz -= kes;
                }
                satir[uz++] = (char)c;
            }
        }
    }

    if (eof && uz > 0 && !quit) {
        (void)satir_isle(satir, uz);    /* satır sonu olmadan biten son satır */
    }
    kuyruk_ekle(ekran_k, OLAY_QUIT, eof ? "eof" : NULL);
    cikis_iste();
    return NULL;
}

/* ---------------------------------------------------------------- */
/* Haberleşme thread'i                                               */
/* ---------------------------------------------------------------- */

typedef struct {
    int rfd;                 /* okuma FIFO'su (her zaman açık)            */
    int wfd;                 /* yazma FIFO'su (-1: bağlı değil)           */
    int bagli;               /* "katıldı" bildirildi ve henüz ayrılmadı   */
    int uyari_verildi;       /* "henüz bağlı değil" uyarısı verildi       */
    int yaz_hata_basildi;    /* ENXIO dışı open hatası bir kez basılsın   */
    char gelen[GELEN_TAMPON];
    size_t gelen_uz;
    olay_t *bek_bas;         /* gönderilmeyi bekleyen mesajlar            */
    olay_t *bek_son;
    size_t bek_ofs;          /* baştaki mesajın yazılmış bayt sayısı      */
} iletisim_t;

static int oku_fifo_ac(iletisim_t *s)
{
    int fd;
    do {
        fd = open(yol_oku, O_RDONLY | O_NONBLOCK);
    } while (fd == -1 && errno == EINTR);
    if (fd == -1) {
        fprintf(stderr, "open(%s): %s\n", yol_oku, strerror(errno));
        return -1;
    }
    cloexec(fd);
    s->rfd = fd;
    return 0;
}

/* Yazma FIFO'sunu açmayı dener. Okuyucu yoksa ENXIO döner: bağlı değil. */
static void yaz_fifo_ac(iletisim_t *s)
{
    if (s->wfd != -1) {
        return;
    }
    int fd;
    do {
        fd = open(yol_yaz, O_WRONLY | O_NONBLOCK);
    } while (fd == -1 && errno == EINTR);
    if (fd == -1) {
        if (errno != ENXIO && !s->yaz_hata_basildi) {
            fprintf(stderr, "open(%s): %s\n", yol_yaz, strerror(errno));
            s->yaz_hata_basildi = 1;
        }
        return;
    }
    cloexec(fd);
    s->wfd = fd;
    s->bek_ofs = 0;
    if (!s->bagli) {
        s->bagli = 1;
        s->uyari_verildi = 0;
        bildir("[%c sohbete katıldı]", karsi);
    }
}

/* Bağlantı koptu: yazma ucunu kapat, (bağlıysa) ayrıldı bildir. */
static void baglanti_koptu(iletisim_t *s)
{
    if (s->wfd != -1) {
        close(s->wfd);
        s->wfd = -1;
    }
    s->bek_ofs = 0;
    if (s->bagli) {
        s->bagli = 0;
        bildir("[%c sohbetten ayrıldı]", karsi);
    }
}

/* Baştaki bekleyen mesajı yazmayı dener.
 * 1: tamam, 0: şimdi olmaz (EAGAIN), -1: bağlantı koptu. */
static int bas_mesaji_yaz(iletisim_t *s)
{
    char tmp[MAX_MESAJ + 2];
    size_t n = strlen(s->bek_bas->metin);
    if (n > MAX_MESAJ) {
        n = MAX_MESAJ;
    }
    memcpy(tmp, s->bek_bas->metin, n);
    tmp[n++] = '\n';

    while (s->bek_ofs < n) {
        ssize_t r = write(s->wfd, tmp + s->bek_ofs, n - s->bek_ofs);
        if (r >= 0) {
            s->bek_ofs += (size_t)r;
            continue;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        if (errno != EPIPE) {
            perror("write(FIFO)");
        }
        return -1;
    }
    return 1;
}

static void bekleyenleri_gonder(iletisim_t *s)
{
    while (s->bek_bas != NULL && s->wfd != -1) {
        int r = bas_mesaji_yaz(s);
        if (r == 1) {
            olay_t *o = s->bek_bas;
            s->bek_bas = o->sonraki;
            if (s->bek_bas == NULL) {
                s->bek_son = NULL;
            }
            s->bek_ofs = 0;
            olay_serbest(o);
            atomic_fetch_add(&gonderilen_sayi, 1);
        } else if (r == 0) {
            break;
        } else {
            baglanti_koptu(s);
            break;
        }
    }
    if (s->bek_bas != NULL && s->wfd == -1 && !s->uyari_verildi) {
        s->uyari_verildi = 1;
        bildir("[%c henüz bağlı değil, mesaj bağlantı kurulunca gönderilecek]", karsi);
    }
}

/* Giden kuyruktaki her şeyi yerel bekleyen listesine taşır. */
static void giden_kuyrugu_bosalt(iletisim_t *s)
{
    kuyruk_uyandir_bosalt(giden_k);
    olay_t *o;
    while ((o = kuyruk_al_dene(giden_k)) != NULL) {
        if (o->tip == OLAY_STATS) {
            /* Bu noktaya kadar alınmış mesajlardan yazılabilenleri yaz, sonra
             * sayaçları göster. Bekleme listesi (karşı taraf yok) /stats'ı
             * bloklamaz. */
            yaz_fifo_ac(s);
            bekleyenleri_gonder(s);
            kuyruk_ekle(ekran_k, OLAY_STATS, NULL);
            kuyruk_ekle(ekran_k, OLAY_PROMPT, NULL);
            olay_serbest(o);
            continue;
        }
        if (o->tip != OLAY_MESAJ || o->metin == NULL) {
            olay_serbest(o);
            continue;
        }
        if (s->bek_son != NULL) {
            s->bek_son->sonraki = o;
        } else {
            s->bek_bas = o;
        }
        s->bek_son = o;
    }
}

/* Gelen tamponu '\n' ile böler; her tam satır bir mesajdır. */
static void gelen_mesaj_yolla(const char *p, size_t n)
{
    while (n > 0 && p[n - 1] == '\r') {
        n--;
    }
    if (n == 0) {
        return;                         /* boş satır mesaj sayılmaz */
    }
    char *kopya = malloc(n + 1);
    if (kopya == NULL) {
        perror("malloc");
        return;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        /* Terminal kaçış dizilerini ve kontrol karakterlerini etkisiz kıl. */
        kopya[i] = ((c < 0x20 && c != '\t') || c == 0x7F) ? '?' : (char)c;
    }
    kopya[n] = '\0';
    atomic_fetch_add(&alinan_sayi, 1);
    kuyruk_ekle(ekran_k, OLAY_MESAJ, kopya);
    free(kopya);
}

static void satirlari_ayir(iletisim_t *s)
{
    size_t bas = 0;
    for (;;) {
        char *nl = memchr(s->gelen + bas, '\n', s->gelen_uz - bas);
        if (nl == NULL) {
            break;
        }
        size_t n = (size_t)(nl - (s->gelen + bas));
        gelen_mesaj_yolla(s->gelen + bas, n);
        bas += n + 1;
    }
    if (bas > 0) {
        memmove(s->gelen, s->gelen + bas, s->gelen_uz - bas);
        s->gelen_uz -= bas;
    }
    if (s->gelen_uz == sizeof s->gelen) {  /* satır sonu gelmedi: zorla böl */
        gelen_mesaj_yolla(s->gelen, s->gelen_uz);
        s->gelen_uz = 0;
    }
}

/* Okuma FIFO'sundaki mevcut veriyi okur. EOF olursa FIFO'yu kapatıp yeniden
 * açar (açmazsak poll() sürekli POLLHUP döner ve CPU %100 olur).
 * Başarıda 0, kurtarılamaz hatada -1 döner. */
static int gelen_isle(iletisim_t *s)
{
    for (;;) {
        char parca[2048];
        ssize_t r = read(s->rfd, parca, sizeof parca);
        if (r > 0) {
            /* Tampona (taşmadan) ekle; her eklemeden sonra satırları ayır. */
            size_t kopyalanan = 0;
            while (kopyalanan < (size_t)r) {
                size_t bos = sizeof s->gelen - s->gelen_uz;
                size_t k = (size_t)r - kopyalanan;
                if (k > bos) {
                    k = bos;
                }
                memcpy(s->gelen + s->gelen_uz, parca + kopyalanan, k);
                s->gelen_uz += k;
                kopyalanan += k;
                satirlari_ayir(s);
            }
            continue;
        }
        if (r == -1) {
            if (errno == EINTR) {
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                perror("read(FIFO)");
                return -1;
            }
            return 0;
        }
        /* r == 0: yazan taraf kapandı (EOF). */
        s->gelen_uz = 0;                /* yarım kalan satır atılır */
        baglanti_koptu(s);
        close(s->rfd);
        s->rfd = -1;
        return oku_fifo_ac(s);
    }
}

static void *haberlesme_thread(void *arg)
{
    (void)arg;
    iletisim_t *s = calloc(1, sizeof *s);
    if (s == NULL) {
        perror("calloc");
        cikis_iste();
        return NULL;
    }
    s->rfd = -1;
    s->wfd = -1;

    if (oku_fifo_ac(s) == -1) {
        free(s);
        cikis_iste();
        return NULL;
    }

    struct pollfd pf[3];
    pf[0].events = POLLIN;
    pf[1].fd = kuyruk_uyandir_fd(giden_k);
    pf[1].events = POLLIN;
    pf[2].fd = durdur_pipe[0];
    pf[2].events = POLLIN;

    for (;;) {
        if (kapaniyor()) {
            break;
        }
        yaz_fifo_ac(s);
        giden_kuyrugu_bosalt(s);
        bekleyenleri_gonder(s);

        /* Bağlı değilsek yeniden bağlanmayı sık dene; yazma engelliyse kısa bekle. */
        int zaman_asimi = 500;
        if (s->wfd == -1) {
            zaman_asimi = 250;
        } else if (s->bek_bas != NULL) {
            zaman_asimi = 100;
        }

        pf[0].fd = s->rfd;
        pf[0].revents = pf[1].revents = pf[2].revents = 0;
        int r = poll(pf, 3, zaman_asimi);
        if (r == -1) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll(haberleşme)");
            cikis_iste();
            break;
        }
        if (pf[2].revents != 0) {
            break;
        }
        if (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (gelen_isle(s) == -1) {
                cikis_iste();
                break;
            }
        } else if (pf[0].revents & POLLNVAL) {
            fprintf(stderr, "Okuma FIFO'su geçersiz\n");
            cikis_iste();
            break;
        }
    }

    /* Kapanış: bekleyen giden mesajları bağlıysa bir kez göndermeyi dene. */
    giden_kuyrugu_bosalt(s);
    yaz_fifo_ac(s);
    if (s->wfd != -1) {
        bekleyenleri_gonder(s);
    }

    size_t iletilemeyen = 0;
    for (olay_t *k = s->bek_bas; k != NULL; k = k->sonraki) {
        iletilemeyen++;
    }
    if (iletilemeyen > 0) {
        fprintf(stderr, "[uyarı] %zu mesaj karşı tarafa iletilemedi\n", iletilemeyen);
    }

    olay_t *o = s->bek_bas;
    while (o != NULL) {
        olay_t *sonraki = o->sonraki;
        olay_serbest(o);
        o = sonraki;
    }
    if (s->rfd != -1) {
        close(s->rfd);
    }
    if (s->wfd != -1) {
        close(s->wfd);
    }
    free(s);
    return NULL;
}

/* ---------------------------------------------------------------- */
/* Ekran thread'i (stdout'a yazan tek thread)                        */
/* ---------------------------------------------------------------- */

static int prompt_gorunur;   /* yalnızca ekran thread'i kullanır */

static void prompt_yaz(void)
{
    printf("%c> ", rol);
    fflush(stdout);
    prompt_gorunur = 1;
}

/* Asenkron gelen satırı (mesaj / bildirim) basar ve prompt'u yeniler. */
static void asenkron_yaz(const char *onek, const char *metin)
{
    if (ekran_tty) {
        /* Mevcut satırı sil, mesajı bas, prompt'u yeniden yaz. */
        printf("\r\033[K%s%s\n%c> ", onek, metin, rol);
    } else {
        printf("%s%s%s\n%c> ", prompt_gorunur ? "\n" : "", onek, metin, rol);
    }
    fflush(stdout);
    prompt_gorunur = 1;
}

static void *ekran_thread(void *arg)
{
    (void)arg;
    prompt_yaz();

    for (;;) {
        olay_t *o = kuyruk_al(ekran_k);
        if (o == NULL) {                /* kuyruk kapalı ve boş */
            if (ekran_tty && prompt_gorunur) {
                fputs("\n", stdout);
                fflush(stdout);
            }
            break;
        }
        int cik = 0;
        if (atomic_load(&sinyal_kapanisi) &&
            (o->tip == OLAY_MESAJ || o->tip == OLAY_SISTEM)) {
            olay_serbest(o);            /* sinyalle kapanışta kalan çıktı atılır */
            continue;
        }
        switch (o->tip) {
        case OLAY_MESAJ: {
            char onek[8];
            snprintf(onek, sizeof onek, "[%c] ", karsi);
            asenkron_yaz(onek, o->metin != NULL ? o->metin : "");
            break;
        }
        case OLAY_SISTEM:
            asenkron_yaz("", o->metin != NULL ? o->metin : "");
            break;
        case OLAY_STATS:
            printf("Gönderilen=%lu  Alınan=%lu\n",
                   (unsigned long)atomic_load(&gonderilen_sayi),
                   (unsigned long)atomic_load(&alinan_sayi));
            fflush(stdout);
            prompt_gorunur = 0;
            break;
        case OLAY_PROMPT:
            prompt_yaz();
            break;
        case OLAY_QUIT:
            if (ekran_tty && prompt_gorunur && o->metin != NULL) {
                fputs("\n", stdout);    /* Ctrl+D sonrası imleci alt satıra al */
                fflush(stdout);
            }
            cik = 1;
            break;
        }
        olay_serbest(o);
        if (cik) {
            break;
        }
    }
    return NULL;
}

/* ---------------------------------------------------------------- */
/* main                                                              */
/* ---------------------------------------------------------------- */

static void kullanim(const char *prog)
{
    fprintf(stderr, "Kullanım: %s A|B\n", prog);
    fprintf(stderr, "  İki ayrı terminalde sırayla './sohbet A' ve './sohbet B' çalıştırın.\n");
}

int main(int argc, char *argv[])
{
    if (argc != 2 || argv[1][0] == '\0' || argv[1][1] != '\0') {
        kullanim(argv[0]);
        return 1;
    }
    char c = argv[1][0];
    if (c == 'a') {
        c = 'A';
    } else if (c == 'b') {
        c = 'B';
    }
    if (c != 'A' && c != 'B') {
        kullanim(argv[0]);
        return 1;
    }
    rol = c;
    karsi = (c == 'A') ? 'B' : 'A';

    /* SIGPIPE yok sayılır: kopuk FIFO'ya yazım EPIPE olarak döner. */
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("signal(SIGPIPE)");
        return 1;
    }

    /* Thread'ler oluşturulmadan ÖNCE sinyaller bloklanır (maske miras kalır). */
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGHUP);
    int hata = pthread_sigmask(SIG_BLOCK, &set, NULL);
    if (hata != 0) {
        fprintf(stderr, "pthread_sigmask: %s\n", strerror(hata));
        return 1;
    }

    /* FIFO yolları. */
    const char *dizin = getenv("SOHBET_FIFO_DIR");
    if (dizin == NULL || dizin[0] == '\0') {
        dizin = "/tmp";
    }
    char yol_ab[YOL_UZUNLUK], yol_ba[YOL_UZUNLUK];
    int n1 = snprintf(yol_ab, sizeof yol_ab, "%s/sohbet_A_to_B", dizin);
    int n2 = snprintf(yol_ba, sizeof yol_ba, "%s/sohbet_B_to_A", dizin);
    if (n1 < 0 || n2 < 0 || (size_t)n1 >= sizeof yol_ab || (size_t)n2 >= sizeof yol_ba) {
        fprintf(stderr, "Hata: SOHBET_FIFO_DIR yolu çok uzun.\n");
        return 1;
    }
    if (fifo_hazirla(yol_ab) == -1 || fifo_hazirla(yol_ba) == -1) {
        return 1;
    }

    /* Aynı rolden ikinci prosesi engelle: <dizin>/sohbet_<ROL>.lock üzerinde
     * flock. Kilit proses ölünce (konteyner yeniden başlarken de) otomatik
     * bırakılır. */
    char yol_kilit[YOL_UZUNLUK];
    int n3 = snprintf(yol_kilit, sizeof yol_kilit, "%s/sohbet_%c.lock", dizin, rol);
    if (n3 < 0 || (size_t)n3 >= sizeof yol_kilit) {
        fprintf(stderr, "Hata: SOHBET_FIFO_DIR yolu çok uzun.\n");
        return 1;
    }
    int kilit_fd;
    do {
        kilit_fd = open(yol_kilit, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    } while (kilit_fd == -1 && errno == EINTR);
    if (kilit_fd == -1) {
        fprintf(stderr, "open(%s): %s\n", yol_kilit, strerror(errno));
        return 1;
    }
    while (flock(kilit_fd, LOCK_EX | LOCK_NB) == -1) {
        if (errno == EINTR) {
            continue;
        }
        if (errno == EWOULDBLOCK) {
            fprintf(stderr, "Hata: %c rolü zaten çalışıyor\n", rol);
        } else {
            fprintf(stderr, "flock(%s): %s\n", yol_kilit, strerror(errno));
        }
        close(kilit_fd);
        return 1;
    }
    snprintf(yol_yaz, sizeof yol_yaz, "%s", rol == 'A' ? yol_ab : yol_ba);
    snprintf(yol_oku, sizeof yol_oku, "%s", rol == 'A' ? yol_ba : yol_ab);

    ekran_tty = isatty(STDOUT_FILENO);

    if (boru_ac(durdur_pipe) == -1) {
        return 1;
    }
    giden_k = kuyruk_olustur(1);
    ekran_k = kuyruk_olustur(0);
    if (giden_k == NULL || ekran_k == NULL) {
        kuyruk_yok_et(giden_k);
        kuyruk_yok_et(ekran_k);
        close(durdur_pipe[0]);
        close(durdur_pipe[1]);
        return 1;
    }

    pthread_t t_ekran, t_haber, t_konsol;
    int ekran_ok = 0, haber_ok = 0, konsol_ok = 0;
    int cikis_kodu = 0;

    hata = pthread_create(&t_ekran, NULL, ekran_thread, NULL);
    if (hata == 0) {
        ekran_ok = 1;
        hata = pthread_create(&t_haber, NULL, haberlesme_thread, NULL);
    }
    if (hata == 0) {
        haber_ok = 1;
        hata = pthread_create(&t_konsol, NULL, konsol_thread, NULL);
    }
    if (hata == 0) {
        konsol_ok = 1;
    } else {
        fprintf(stderr, "pthread_create: %s\n", strerror(hata));
        cikis_kodu = 1;
        kapat();
    }

    /* Kapanış sinyalini bekle: SIGINT, SIGTERM veya /quit'ten gelen SIGUSR1. */
    if (cikis_kodu == 0) {
        int sig;
        int r;
        do {
            r = sigwait(&set, &sig);
        } while (r == EINTR);
        if (r != 0) {
            fprintf(stderr, "sigwait: %s\n", strerror(r));
        } else if (sig != SIGUSR1) {
            atomic_store(&sinyal_kapanisi, 1);
        }
    }
    kapat();

    if (konsol_ok) {
        pthread_join(t_konsol, NULL);
    }
    if (haber_ok) {
        pthread_join(t_haber, NULL);
    }
    if (ekran_ok) {
        pthread_join(t_ekran, NULL);
    }

    close(durdur_pipe[0]);
    close(durdur_pipe[1]);
    kuyruk_yok_et(giden_k);
    kuyruk_yok_et(ekran_k);
    close(kilit_fd);
    return cikis_kodu;
}
