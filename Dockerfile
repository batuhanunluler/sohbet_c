# Aşama 1: derleme
FROM debian:bookworm-slim AS derle
RUN apt-get update \
    && apt-get install -y --no-install-recommends build-essential make \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY Makefile ./
COPY *.c *.h ./
RUN make

# Aşama 2: çalışma
FROM debian:bookworm-slim
ENV LANG=C.UTF-8
WORKDIR /app
COPY --from=derle /src/sohbet /app/sohbet
# Rol docker-compose.yml içinde 'command' ile verilir (A veya B).
CMD ["./sohbet", "A"]
