FROM debian:bookworm-slim
RUN apt-get update \
    && apt-get install -y --no-install-recommends gdb=13.1-3 g++ cmake make ca-certificates \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /lab
