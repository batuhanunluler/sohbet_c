/*
 * kuyruk.h - Thread-safe olay kuyruğu (mutex + condition variable).
 *
 * Kuyruk, thread'ler arası olay iletimi için kullanılır. İsteğe bağlı bir
 * "uyandırma pipe'ı" içerir: kuyruğa her ekleme yapıldığında pipe'a 1 bayt
 * yazılır; böylece tüketici thread poll() ile hem dosya tanımlayıcılarını hem
 * de kuyruğu tek bir çağrıda bekleyebilir.
 */
#ifndef KUYRUK_H
#define KUYRUK_H

#include <pthread.h>
#include <stddef.h>

/* Kuyruktan geçen olay tipleri. */
typedef enum {
    OLAY_MESAJ,   /* Gelen / giden sohbet mesajı (metin alanı dolu)        */
    OLAY_SISTEM,  /* Sistem bildirimi: katıldı / ayrıldı / uyarı           */
    OLAY_STATS,   /* /stats komutu: sayaçları göster                       */
    OLAY_PROMPT,  /* Prompt'u yeniden bas                                  */
    OLAY_QUIT     /* Ekran thread'i sonlansın (metin "eof" olabilir)       */
} olay_tipi_t;

typedef struct olay {
    olay_tipi_t tip;
    char *metin;          /* malloc ile ayrılmış, olabilir NULL */
    struct olay *sonraki;
} olay_t;

typedef struct {
    pthread_mutex_t kilit;
    pthread_cond_t dolu;
    olay_t *bas;
    olay_t *son;
    size_t uzunluk;
    int kapali;
    int uyandir_oku;      /* uyandırma pipe'ının okuma ucu (yoksa -1)  */
    int uyandir_yaz;      /* uyandırma pipe'ının yazma ucu (yoksa -1)  */
} kuyruk_t;

/* Yeni kuyruk oluşturur. uyandirma_borusu != 0 ise uyandırma pipe'ı açılır.
 * Hata durumunda NULL döner. */
kuyruk_t *kuyruk_olustur(int uyandirma_borusu);

/* Olay ekler (metin kopyalanır). Başarıda 0, hatada -1 döner. */
int kuyruk_ekle(kuyruk_t *k, olay_tipi_t tip, const char *metin);

/* Bloklayarak olay alır. Kuyruk kapatılmış ve boşsa NULL döner.
 * Dönen olay olay_serbest() ile serbest bırakılmalıdır. */
olay_t *kuyruk_al(kuyruk_t *k);

/* Bloklamadan olay almayı dener; boşsa NULL döner. */
olay_t *kuyruk_al_dene(kuyruk_t *k);

/* Kuyruğu kapatır ve bekleyen tüm tüketicileri uyandırır (broadcast). */
void kuyruk_kapat(kuyruk_t *k);

/* Uyandırma pipe'ının okuma ucunu verir (poll için). Yoksa -1. */
int kuyruk_uyandir_fd(const kuyruk_t *k);

/* Uyandırma pipe'ındaki baytları boşaltır. */
void kuyruk_uyandir_bosalt(kuyruk_t *k);

/* Tek bir olayı serbest bırakır. */
void olay_serbest(olay_t *o);

/* Kuyruğu ve içindeki tüm olayları serbest bırakır, fd'leri kapatır. */
void kuyruk_yok_et(kuyruk_t *k);

#endif /* KUYRUK_H */
