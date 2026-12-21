# The Linux job's machine for ci/local.sh: the ubuntu-26.04 runner of .github/workflows/ci.yml
# (its OS, its default compiler GCC 15, its CMake 4.5.1 from Kitware) and the job's packages
# (ci/linux-setup.sh, as on the runner). Keep it in step with the runner image's readme:
# https://github.com/actions/runner-images/blob/main/images/ubuntu/Ubuntu2604-Readme.md
FROM ubuntu:26.04@sha256:a8417def3fc37c2d8cf513fe69ef871d415a45a27847779fae461c5047710edd
ARG CMAKE_VERSION=4.5.1
ARG CMAKE_SHA256=83b71181fb62b4fe8f26067a9321448572e7a43bd04ff6c7f54a24c33698f16d
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends gcc g++ make ca-certificates curl sudo git \
 && rm -rf /var/lib/apt/lists/*
RUN curl -fsSL -o /tmp/cmake.tgz "https://github.com/Kitware/CMake/releases/download/v${CMAKE_VERSION}/cmake-${CMAKE_VERSION}-linux-x86_64.tar.gz" \
 && echo "${CMAKE_SHA256}  /tmp/cmake.tgz" | sha256sum -c - \
 && tar -xzf /tmp/cmake.tgz -C /opt \
 && ln -s /opt/cmake-${CMAKE_VERSION}-linux-x86_64/bin/* /usr/local/bin/ \
 && rm /tmp/cmake.tgz
COPY common.sh lib.sh linux-setup.sh /ci/
RUN DEBIAN_FRONTEND=noninteractive /ci/linux-setup.sh && rm -rf /var/lib/apt/lists/* /ci
