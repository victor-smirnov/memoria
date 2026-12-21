# Development image for Memoria: Ubuntu 26.04 with every build dependency
# from docker/ubuntu-packages.txt. The source tree is mounted at run time
# (see shell.sh), so the image does not need rebuilding when the code changes.

FROM ubuntu:26.04

COPY ubuntu-packages.txt /tmp/ubuntu-packages.txt

RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive xargs -a /tmp/ubuntu-packages.txt apt-get install -y --no-install-recommends \
 && rm -rf /var/lib/apt/lists/* /tmp/ubuntu-packages.txt

WORKDIR /memoria
