# İşletim Sistemleri Ödevi - FIFO tabanlı çift yönlü sohbet
# Öğrenci no: 241213053

CC      = gcc
CFLAGS  = -Wall -Wextra -Wpedantic -std=c11 -O2 -pthread -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE
LDFLAGS = -pthread

HEDEF   = sohbet
NESNELER = sohbet.o kuyruk.o
ZIPADI  = 241213053_IsletimSistemleri_Odev
ZIPDOSYALARI = README.md Makefile $(wildcard *.c) $(wildcard *.h) Dockerfile docker-compose.yml .dockerignore tests/test.sh

.PHONY: all clean zip

all: $(HEDEF)

$(HEDEF): $(NESNELER)
	$(CC) $(CFLAGS) -o $@ $(NESNELER) $(LDFLAGS)

%.o: %.c kuyruk.h
	$(CC) $(CFLAGS) -c -o $@ $<

# FIFO'lar hem /tmp altından hem de SOHBET_FIFO_DIR tanımlıysa oradan silinir.
clean:
	rm -f $(HEDEF) *.o $(ZIPADI).zip
	rm -f /tmp/sohbet_A_to_B /tmp/sohbet_B_to_A /tmp/sohbet_A.lock /tmp/sohbet_B.lock
	@if [ -n "$$SOHBET_FIFO_DIR" ]; then \
		rm -f "$$SOHBET_FIFO_DIR/sohbet_A_to_B" "$$SOHBET_FIFO_DIR/sohbet_B_to_A" \
			"$$SOHBET_FIFO_DIR/sohbet_A.lock" "$$SOHBET_FIFO_DIR/sohbet_B.lock"; \
	fi
	rm -rf .zip_gecici

# Teslim ZIP'i: dosyalar ZIP içinde $(ZIPADI)/ klasörü altında yer alır.
zip:
	@command -v zip >/dev/null 2>&1 || { \
		echo "Hata: 'zip' komutu bulunamadı. Kurmak için: sudo apt-get install zip" >&2; \
		exit 1; }
	rm -rf .zip_gecici $(ZIPADI).zip
	mkdir -p .zip_gecici/$(ZIPADI)
	mkdir -p .zip_gecici/$(ZIPADI)/tests
	cp $(filter-out tests/test.sh,$(ZIPDOSYALARI)) .zip_gecici/$(ZIPADI)/
	cp tests/test.sh .zip_gecici/$(ZIPADI)/tests/
	cd .zip_gecici && zip -r ../$(ZIPADI).zip $(ZIPADI)
	rm -rf .zip_gecici
	@echo "Oluşturuldu: $(ZIPADI).zip"
