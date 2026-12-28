FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    g++-14 gcc-14 cmake ninja-build valgrind python3 git ca-certificates && rm -rf /var/lib/apt/lists/*
ENV CC=gcc-14 CXX=g++-14
