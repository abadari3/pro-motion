FROM docker.io/library/ubuntu:22.04

RUN apt-get update && apt-get install -y \
    clang \
    cmake \
    linux-libc-dev \
    libasound2-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /project
