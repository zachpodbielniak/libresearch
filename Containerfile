# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Two-stage build of libresearch. Build with `make container` (podman).
# The runtime image holds the binaries, modules and runtime libraries only,
# runs unprivileged, and listens on 0.0.0.0:8087 in hosted mode.

FROM registry.fedoraproject.org/fedora:44 AS build
RUN dnf install -y --setopt=install_weak_deps=False \
        gcc make pkgconf-pkg-config glib2-devel libsoup3-devel json-glib-devel \
        libxml2-devel libyaml-devel git \
    && dnf clean all
WORKDIR /src
COPY . .
RUN test -f deps/htmx-glib/Makefile || { echo "run 'git submodule update --init' before building"; exit 1; } \
    && make -j"$(nproc)" PREFIX=/usr SYSCONFDIR=/etc all \
    && make PREFIX=/usr SYSCONFDIR=/etc DESTDIR=/out install

FROM registry.fedoraproject.org/fedora-minimal:44
RUN microdnf install -y --setopt=install_weak_deps=0 \
        glib2 libsoup3 json-glib libxml2 libyaml curl ca-certificates \
    && microdnf clean all \
    && useradd --system --home-dir /var/cache/libresearch --create-home libresearch
COPY --from=build /out/usr/ /usr/
COPY data/container-config.yaml /etc/libresearch/config.yaml
ENV LIBRESEARCH_CONFIG=/etc/libresearch/config.yaml \
    XDG_CACHE_HOME=/var/cache
USER libresearch
EXPOSE 8087
VOLUME /var/cache/libresearch
HEALTHCHECK --interval=60s CMD curl -fsS http://127.0.0.1:8087/healthz || exit 1
ENTRYPOINT ["/usr/bin/libresearchd"]
