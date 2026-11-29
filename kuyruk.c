/*
 * kuyruk.c - Thread-safe olay kuyruğu gerçekleştirimi.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kuyruk.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* fd'yi bloklamayan ve exec'te kapanan yapar. */
static int fd_ayarla(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    if (fl == -1 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) == -1) {
        return -1;
    }
    int fdfl = fcntl(fd, F_GETFD);
    if (fdfl == -1 || fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC) == -1) {
        return -1;
    }
    return 0;
}

kuyruk_t *kuyruk_olustur(int uyandirma_borusu)
{
    kuyruk_t *k = calloc(1, sizeof *k);
    if (k == NULL) {
        perror("calloc");
        return NULL;
    }
    k->uyandir_oku = -1;
    k->uyandir_yaz = -1;

    if (pthread_mutex_init(&k->kilit, NULL) != 0) {
        fprintf(stderr, "pthread_mutex_init başarısız\n");
        free(k);
        return NULL;
    }
    if (pthread_cond_init(&k->dolu, NULL) != 0) {
        fprintf(stderr, "pthread_cond_init başarısız\n");
        pthread_mutex_destroy(&k->kilit);
        free(k);
        return NULL;
    }

    if (uyandirma_borusu) {
        int p[2];
        if (pipe(p) == -1) {
            perror("pipe");
            pthread_cond_destroy(&k->dolu);
            pthread_mutex_destroy(&k->kilit);
            free(k);
            return NULL;
        }
        if (fd_ayarla(p[0]) == -1 || fd_ayarla(p[1]) == -1) {
            perror("fcntl");
            close(p[0]);
            close(p[1]);
            pthread_cond_destroy(&k->dolu);
            pthread_mutex_destroy(&k->kilit);
            free(k);
            return NULL;
        }
        k->uyandir_oku = p[0];
        k->uyandir_yaz = p[1];
    }
    return k;
}

int kuyruk_ekle(kuyruk_t *k, olay_tipi_t tip, const char *metin)
{
    olay_t *o = calloc(1, sizeof *o);
    if (o == NULL) {
        perror("calloc");
        return -1;
    }
    o->tip = tip;
    if (metin != NULL) {
        o->metin = strdup(metin);
        if (o->metin == NULL) {
            perror("strdup");
            free(o);
            return -1;
        }
    }

    pthread_mutex_lock(&k->kilit);
    if (k->son != NULL) {
        k->son->sonraki = o;
    } else {
        k->bas = o;
    }
    k->son = o;
    k->uzunluk++;
    pthread_cond_signal(&k->dolu);
    pthread_mutex_unlock(&k->kilit);

    /* Uyandırma baytı: pipe doluysa (EAGAIN) zaten uyandırılmıştır. */
    if (k->uyandir_yaz != -1) {
        ssize_t r;
        do {
            r = write(k->uyandir_yaz, "x", 1);
        } while (r == -1 && errno == EINTR);
    }
    return 0;
}

/* Kilit altında çağrılır. */
static olay_t *bastan_cikar(kuyruk_t *k)
{
    olay_t *o = k->bas;
    if (o != NULL) {
        k->bas = o->sonraki;
        if (k->bas == NULL) {
            k->son = NULL;
        }
        o->sonraki = NULL;
        k->uzunluk--;
    }
    return o;
}

olay_t *kuyruk_al(kuyruk_t *k)
{
    pthread_mutex_lock(&k->kilit);
    while (k->bas == NULL && !k->kapali) {
        pthread_cond_wait(&k->dolu, &k->kilit);
    }
    olay_t *o = bastan_cikar(k);
    pthread_mutex_unlock(&k->kilit);
    return o;
}

olay_t *kuyruk_al_dene(kuyruk_t *k)
{
    pthread_mutex_lock(&k->kilit);
    olay_t *o = bastan_cikar(k);
    pthread_mutex_unlock(&k->kilit);
    return o;
}

void kuyruk_kapat(kuyruk_t *k)
{
    pthread_mutex_lock(&k->kilit);
    k->kapali = 1;
    pthread_cond_broadcast(&k->dolu);
    pthread_mutex_unlock(&k->kilit);
}

int kuyruk_uyandir_fd(const kuyruk_t *k)
{
    return k->uyandir_oku;
}

void kuyruk_uyandir_bosalt(kuyruk_t *k)
{
    if (k->uyandir_oku == -1) {
        return;
    }
    char tmp[64];
    for (;;) {
        ssize_t r = read(k->uyandir_oku, tmp, sizeof tmp);
        if (r > 0) {
            continue;
        }
        if (r == -1 && errno == EINTR) {
            continue;
        }
        break; /* 0, EAGAIN veya başka hata */
    }
}

void olay_serbest(olay_t *o)
{
    if (o != NULL) {
        free(o->metin);
        free(o);
    }
}

void kuyruk_yok_et(kuyruk_t *k)
{
    if (k == NULL) {
        return;
    }
    olay_t *o;
    while ((o = bastan_cikar(k)) != NULL) {
        olay_serbest(o);
    }
    if (k->uyandir_oku != -1) {
        close(k->uyandir_oku);
    }
    if (k->uyandir_yaz != -1) {
        close(k->uyandir_yaz);
    }
    pthread_cond_destroy(&k->dolu);
    pthread_mutex_destroy(&k->kilit);
    free(k);
}
