FROM docker.io/library/ubuntu:22.04

RUN apt-get update && apt-get install -y \
    clang \
    cmake \
    ninja-build \
    linux-libc-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /project
