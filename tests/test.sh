#!/usr/bin/env bash
# Otomatik testler: pipe ile beslenen iki proses üzerinden senaryo kontrolü.
# Kullanım: tests/test.sh [sohbet_ikili_dosyası]   (varsayılan: ./sohbet)
# Her senaryo kendi geçici FIFO dizinini kullanır.

BIN="$(readlink -f "${1:-./sohbet}")"
[ -x "$BIN" ] || { echo "İkili dosya bulunamadı: $BIN (önce make çalıştırın)"; exit 2; }

KOK="$(mktemp -d /tmp/sohbet_test.XXXXXX)"
GECEN=0
KALAN=0
PIDLER=()

temizle() {
    for p in "${PIDLER[@]}"; do kill -9 "$p" 2>/dev/null; done
    # Arka plan besleyicileri de sonlandır.
    jobs -p | xargs -r kill -9 2>/dev/null
    rm -rf "$KOK"
}
trap temizle EXIT

tamam() { echo "  [GEÇTİ] $1"; GECEN=$((GECEN+1)); }
hata()  { echo "  [KALDI] $1"; KALAN=$((KALAN+1)); }

# iceriyor DOSYA METIN AÇIKLAMA
iceriyor() {
    if grep -qF -- "$2" "$1"; then tamam "$3"; else hata "$3 (beklenen: '$2')"; echo "    --- $1:"; sed 's/^/    | /' "$1"; fi
}
iceriyor_degil() {
    if grep -qF -- "$2" "$1"; then hata "$3 (beklenmeyen: '$2')"; sed 's/^/    | /' "$1"; else tamam "$3"; fi
}

# baslat SENARYO ROL AD 'KOMUT DİZİSİ'
#   Komut dizisi bir kabuk parçasıdır (sleep/echo); çıktısı prosesin stdin'ine gider.
#   PID, SON_PID değişkenine yazılır.
baslat() {
    local dizin="$KOK/$1" rol="$2" ad="$3" betik="$4"
    mkdir -p "$dizin"
    mkfifo "$dizin/$ad.in"
    ( eval "$betik" ) > "$dizin/$ad.in" &
    SOHBET_FIFO_DIR="$dizin" "$BIN" "$rol" < "$dizin/$ad.in" > "$dizin/$ad.out" 2> "$dizin/$ad.err" &
    SON_PID=$!
    PIDLER+=("$SON_PID")
}

bitis_bekle() { # PID ZAMAN_AŞIMI_SN -> çıkış kodunu $BITIS'e koyar, zaman aşımında 124
    local pid="$1" sn="$2" i=0
    while kill -0 "$pid" 2>/dev/null; do
        sleep 0.1; i=$((i+1))
        if [ "$i" -ge $((sn*10)) ]; then BITIS=124; return; fi
    done
    wait "$pid" 2>/dev/null; BITIS=$?
}

cpu_tikleri() { # /proc/PID/stat utime+stime
    awk '{print $14+$15}' "/proc/$1/stat"
}

echo "== Senaryo 1: temel çift yönlü mesajlaşma + /stats =="
D="$KOK/s1"
baslat s1 A a 'sleep 1; echo "Merhaba B"; sleep 1.5; echo /stats; sleep 1; echo /quit'
PA=$SON_PID
baslat s1 B b 'sleep 1.7; echo "Merhaba A"; sleep 0.8; echo /stats; sleep 1; echo /quit'
PB=$SON_PID
bitis_bekle $PA 10; CA=$BITIS; bitis_bekle $PB 10; CB=$BITIS
iceriyor "$D/b.out" "[A] Merhaba B" "B, A'nın mesajını aldı"
iceriyor "$D/a.out" "[B] Merhaba A" "A, B'nin mesajını aldı"
iceriyor "$D/a.out" "Gönderilen=1  Alınan=1" "A /stats: Gönderilen=1  Alınan=1 (iki boşluk)"
iceriyor "$D/b.out" "Gönderilen=1  Alınan=1" "B /stats: Gönderilen=1  Alınan=1"
iceriyor "$D/a.out" "A> " "A prompt'u görünüyor"
iceriyor "$D/b.out" "B> " "B prompt'u görünüyor"
iceriyor_degil "$D/b.out" "/stats" "/stats karşıya gönderilmedi"
iceriyor_degil "$D/a.out" "/quit" "/quit karşıya gönderilmedi"
[ "$CA" = 0 ] && [ "$CB" = 0 ] && tamam "/quit ile iki proses de 0 koduyla çıktı" || hata "çıkış kodları A=$CA B=$CB"

echo "== Senaryo 2: B önce açılır, A sonra =="
D="$KOK/s2"
baslat s2 B b 'sleep 0.3; echo "B hazır"; sleep 3.5; echo /stats; sleep 0.5; echo /quit'
PB=$SON_PID
sleep 1.2
baslat s2 A a 'echo "A geldi"; sleep 2; echo /stats; sleep 0.5; echo /quit'
PA=$SON_PID
bitis_bekle $PA 10; bitis_bekle $PB 10
iceriyor "$D/a.out" "[B sohbete katıldı]" "A, B'nin zaten açık olduğunu bildirdi"
iceriyor "$D/b.out" "[A sohbete katıldı]" "B, A'nın katıldığını bildirdi"
iceriyor "$D/b.out" "[A] A geldi" "B, A'nın mesajını aldı"
iceriyor "$D/a.out" "[B] B hazır" "A, B'nin önceden yazdığı (bekleyen) mesajı aldı"

echo "== Senaryo 3: A çıkıp tekrar girer =="
D="$KOK/s3"
baslat s3 B b 'sleep 1; echo "b1"; sleep 2.2; echo "b2-A-yokken"; sleep 2.3; echo "b3"; sleep 3; echo /stats; sleep 0.5; echo /quit'
PB=$SON_PID
baslat s3 A a1 'sleep 0.5; echo "a1-mesaj"; sleep 1; echo /quit'
PA1=$SON_PID
bitis_bekle $PA1 10
sleep 2.5
baslat s3 A a2 'echo "a2-mesaj"; sleep 3; echo /quit'
PA2=$SON_PID
bitis_bekle $PA2 10; bitis_bekle $PB 15
iceriyor "$D/b.out" "[A sohbetten ayrıldı]" "B, A'nın ayrıldığını bildirdi"
iceriyor "$D/b.out" "[A sohbete katıldı]" "B, A'nın (tekrar) katıldığını bildirdi"
iceriyor "$D/b.out" "[A] a1-mesaj" "B, A'nın ilk oturum mesajını aldı"
iceriyor "$D/b.out" "[A] a2-mesaj" "B, A'nın ikinci oturum mesajını aldı"
iceriyor "$D/a2.out" "[B] b3" "A (2. oturum) B'nin mesajını aldı"
iceriyor "$D/a2.out" "[B] b2-A-yokken" "B'nin A yokken yazdığı mesaj bağlanınca iletildi"
iceriyor "$D/b.out" "henüz bağlı değil" "B, bağlı değilken uyarı verdi"
[ "$(grep -c 'henüz bağlı değil' "$D/b.out")" = 1 ] && tamam "uyarı yalnızca bir kez gösterildi" || hata "uyarı sayısı beklenenden farklı"
iceriyor "$D/b.out" "Gönderilen=3  Alınan=2" "B sayaçları doğru (Gönderilen=3  Alınan=2)"

echo "== Senaryo 4: karşı taraf yokken gönderilen mesaj bağlanınca iletilir =="
D="$KOK/s4"
baslat s4 A a 'sleep 0.5; echo "bekleyen-1"; echo "bekleyen-2"; sleep 3.5; echo /stats; sleep 0.5; echo /quit'
PA=$SON_PID
sleep 2.5
baslat s4 B b 'sleep 2.5; echo /stats; sleep 0.3; echo /quit'
PB=$SON_PID
bitis_bekle $PA 10; bitis_bekle $PB 10
iceriyor "$D/a.out" "henüz bağlı değil" "A uyarı verdi"
iceriyor "$D/a.out" "[B sohbete katıldı]" "A, B'nin katıldığını bildirdi"
iceriyor "$D/b.out" "[A] bekleyen-1" "bekleyen mesaj 1 iletildi"
iceriyor "$D/b.out" "[A] bekleyen-2" "bekleyen mesaj 2 iletildi"
iceriyor "$D/a.out" "Gönderilen=2  Alınan=0" "A: Gönderilen sadece başarılı yazımda arttı (=2)"
iceriyor "$D/b.out" "Gönderilen=0  Alınan=2" "B: Alınan=2"
# Sıra kontrolü
SIRA=$(grep -o 'bekleyen-[12]' "$D/b.out" | tr '\n' ' ')
[ "$SIRA" = "bekleyen-1 bekleyen-2 " ] && tamam "mesaj sırası korundu" || hata "sıra bozuk: $SIRA"

echo "== Senaryo 5: SIGTERM / SIGINT ile temiz çıkış =="
for SIG in TERM INT HUP; do
    D="$KOK/s5$SIG"
    baslat "s5$SIG" A a 'sleep 20'
    PA=$SON_PID
    sleep 0.8
    kill -$SIG "$PA"
    bitis_bekle $PA 5
    [ "$BITIS" = 0 ] && tamam "SIG$SIG ile temiz çıkış (kod 0)" || hata "SIG$SIG sonrası çıkış kodu: $BITIS"
done

echo "== Senaryo 6: stdin EOF (Ctrl+D) = /quit =="
D="$KOK/s6"
baslat s6 A a 'sleep 0.5; echo "son-mesaj-eof"'
PA=$SON_PID
baslat s6 B b 'sleep 2.5'
PB=$SON_PID
bitis_bekle $PA 5
[ "$BITIS" = 0 ] && tamam "EOF ile A temiz çıktı" || hata "EOF çıkış kodu: $BITIS"
iceriyor "$D/b.out" "[A] son-mesaj-eof" "EOF öncesi mesaj iletildi"
bitis_bekle $PB 8

echo "== Senaryo 7: boş satır / uzun satır / CRLF =="
D="$KOK/s7"
baslat s7 B b 'sleep 3.5; echo /stats; sleep 0.3; echo /quit'
PB=$SON_PID
UZUN=$(head -c 2500 /dev/zero | tr '\0' 'x')
baslat s7 A a "sleep 0.8; echo ''; echo '   '; printf 'crlf-mesaj\r\n'; echo '$UZUN'; sleep 1.5; echo /stats; sleep 0.3; echo /quit"
PA=$SON_PID
bitis_bekle $PA 10; bitis_bekle $PB 10
iceriyor "$D/b.out" "[A] crlf-mesaj" "CRLF temizlendi"
# 2500 bayt -> 1023 + 1023 + 454 = 3 mesaj; +1 crlf = 4
iceriyor "$D/a.out" "Gönderilen=4  Alınan=0" "boş satırlar gönderilmedi, uzun satır 3 parçaya bölündü"
iceriyor "$D/b.out" "Gönderilen=0  Alınan=4" "B 4 mesaj aldı"
[ "$(awk '/^\[A\] x/ || /\[A\] x/' "$D/b.out" | head -1 | grep -o 'x*' | head -1 | wc -c)" -gt 100 ] && tamam "uzun parça içeriği ulaştı" || hata "uzun parça ulaşmadı"

echo "== Senaryo 8: boşta CPU kullanımı (karşı taraf ayrıldıktan sonra da) =="
D="$KOK/s8"
baslat s8 A a 'sleep 20'
PA=$SON_PID
baslat s8 B b 'sleep 1; echo /quit'
PB=$SON_PID
bitis_bekle $PB 5
sleep 1
iceriyor "$D/a.out" "[B sohbetten ayrıldı]" "A, B'nin ayrıldığını bildirdi"
T1=$(cpu_tikleri $PA); sleep 4; T2=$(cpu_tikleri $PA)
FARK=$((T2-T1))
echo "    4 sn'de CPU tiki farkı: $FARK (100 tik = 1 sn)"
[ "$FARK" -le 3 ] && tamam "karşı taraf ayrıldıktan sonra boşta CPU ~0" || hata "boşta CPU yüksek: $FARK tik"
kill -TERM $PA; bitis_bekle $PA 5

echo "== Senaryo 10: aynı rol ikinci kez başlatılamaz =="
D="$KOK/s10"
baslat s10 A a 'sleep 4'
PA=$SON_PID
sleep 0.8
SOHBET_FIFO_DIR="$D" "$BIN" A </dev/null >"$D/ikinci.out" 2>"$D/ikinci.err"; K=$?
[ "$K" = 1 ] && tamam "ikinci A exit 1 verdi" || hata "ikinci A çıkış kodu: $K"
iceriyor "$D/ikinci.err" "A rolü zaten çalışıyor" "hata mesajı basıldı"
kill -TERM $PA; bitis_bekle $PA 5
SOHBET_FIFO_DIR="$D" "$BIN" A </dev/null >/dev/null 2>&1; K=$?
[ "$K" = 0 ] && tamam "kilit proses ölünce bırakıldı (yeniden başlatılabildi)" || hata "yeniden başlatma kodu: $K"

echo "== Senaryo 11: 20 mesaj + /stats tek yazımda, 50 tur =="
D="$KOK/s11"
baslat s11 B b 'sleep 12'
PB=$SON_PID
sleep 0.3
baslat s11 A a 'P=$(for i in $(seq 1 20); do echo "m$i"; done; echo /stats); sleep 1; for t in $(seq 1 50); do printf "%s\n" "$P"; sleep 0.05; done; sleep 1; echo /quit'
PA=$SON_PID
bitis_bekle $PA 20
BEKLENEN=$(seq 20 20 1000 | tr '\n' ' ')
GERCEK=$(grep -o 'Gönderilen=[0-9]*' "$D/a.out" | cut -d= -f2 | tr '\n' ' ')
[ "$BEKLENEN" = "$GERCEK" ] && tamam "her /stats'ta Gönderilen tam 20'nin katı (50 tur)" || { hata "sayaç dizisi beklenenden farklı"; echo "    $GERCEK"; }
kill -TERM $PB 2>/dev/null; bitis_bekle $PB 5

echo "== Senaryo 12: kapanışta iletilemeyen mesaj uyarısı =="
D="$KOK/s12"
baslat s12 A a 'sleep 0.5; echo "x1"; echo "x2"; sleep 0.5; echo /quit'
PA=$SON_PID
bitis_bekle $PA 8
iceriyor "$D/a.err" "[uyarı] 2 mesaj karşı tarafa iletilemedi" "stderr'e uyarı basıldı"

echo "== Senaryo 9: geçersiz argüman =="
"$BIN" X >/dev/null 2>"$KOK/arg.err"; K1=$?
"$BIN" >/dev/null 2>/dev/null; K2=$?
"$BIN" AB >/dev/null 2>/dev/null; K3=$?
[ $K1 = 1 ] && [ $K2 = 1 ] && [ $K3 = 1 ] && tamam "geçersiz argümanlarda exit 1" || hata "kodlar: $K1 $K2 $K3"
iceriyor "$KOK/arg.err" "Kullanım" "kullanım mesajı basıldı"

echo
echo "SONUÇ: $GECEN geçti, $KALAN kaldı"
[ "$KALAN" = 0 ]
