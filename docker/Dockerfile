# Linux x86_64 host for QNX SDP 8.0 on an Apple Silicon Mac (runs under Rosetta/QEMU emulation).
FROM --platform=linux/amd64 ubuntu:22.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates curl unzip xz-utils file make bash-completion python3 \
      openjdk-17-jre-headless libgtk-3-0 libxtst6 libnss3 \
      qemu-system-x86 qemu-utils openssh-client netcat-openbsd sudo \
    && rm -rf /var/lib/apt/lists/*
ARG UID=501
RUN useradd -m -u ${UID} -s /bin/bash dev && echo 'dev ALL=(ALL) NOPASSWD:ALL' > /etc/sudoers.d/dev
USER dev
WORKDIR /home/dev
