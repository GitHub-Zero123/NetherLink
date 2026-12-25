# syntax=docker/dockerfile:1
# nlk, its MCP server and the web console. Build from the repository root, with submodules:
#   docker compose -f docker/compose.yaml build

FROM debian:trixie-slim AS nlk
RUN apt-get update && apt-get install -y --no-install-recommends cmake g++ ninja-build python3
COPY CMakeLists.txt /src/
COPY cmake /src/cmake
COPY docs /src/docs
COPY external /src/external
COPY third_party /src/third_party
COPY src /src/src
RUN cmake -S /src -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DNETHERLINK_BUILD_TESTS=OFF -DNETHERLINK_BUILD_SPIKES=OFF -DNETHERLINK_BUILD_DEV_TOOLS=OFF \
        -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" \
    && cmake --build /build --target nlk \
    && strip /build/src/host/cli/nlk

FROM debian:trixie-slim AS docs
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates cmake g++ git ninja-build
# Its public parts only. No knowledge directory goes into the image: with one, the program would also
# read absolute paths outside it.
ARG MCDK_ASSISTANT=54bb39e70c7494dc85d837c0b91a95405f6322e9
RUN git init -q /src && cd /src \
    && git fetch -q --depth 1 https://github.com/GitHub-Zero123/mcdk-assistant "$MCDK_ASSISTANT" && git checkout -q FETCH_HEAD \
    && git submodule update --init --depth 1 libs/cppjieba/deps/limonp
RUN cmake -S /src -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DMCDK_BUILD_WEB_SERVER=OFF -DMCDK_ENABLE_PLUGINS=OFF \
    && cmake --build /build --target mcdk-asst-lite mcdk-index-compiler \
    && mkdir /mcdk && cp -r /src/dicts /src/LICENSE /build/mcdk-asst-lite /mcdk/ && strip /mcdk/mcdk-asst-lite \
    && /build/tools/mcdk-index-compiler/mcdk-index-compiler --output-dir /mcdk --dicts-dir /src/dicts --knowledge-dir /src/knowledge \
    && test -f /mcdk/mcdk_index_cache.bin && test -f /mcdk/mcdk_sapi_index_cache.bin

FROM emscripten/emsdk:7.0.5 AS workbench
RUN apt-get update && apt-get install -y --no-install-recommends ninja-build
COPY CMakeLists.txt /src/
COPY cmake /src/cmake
COPY docs /src/docs
COPY external /src/external
COPY third_party /src/third_party
COPY src /src/src
RUN emcmake cmake -S /src -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build /build

FROM python:3.13-slim-trixie AS fonts
RUN apt-get update && apt-get install -y --no-install-recommends fonts-noto-cjk fonts-dejavu-mono
RUN pip install --no-cache-dir fonttools==4.69.1
COPY src/host/web/fonts.py /
COPY src/host/gui /text/gui
COPY src/host/web /text/web
RUN python /fonts.py /fonts --text /text

FROM tailscale/tailscale:stable AS tailscale
# A new volume takes its owner from these directories.
RUN mkdir -p /state /socket && chown 10001:10001 /state /socket
USER 10001:10001
# Not the image's own start script: that one signs in by itself and exits when signed out. The server
# does both, from the console or nlkctl.
ENTRYPOINT ["tailscaled", "--tun=userspace-networking", "--statedir=/state", "--socket=/socket/tailscaled.sock"]

FROM python:3.13-slim-trixie AS server
COPY server/requirements.txt /tmp/
RUN pip install --no-cache-dir -r /tmp/requirements.txt && rm /tmp/requirements.txt
COPY server/pyproject.toml /tmp/server/
COPY server/netherlink_server /tmp/server/netherlink_server
RUN pip install --no-cache-dir --no-deps /tmp/server && rm -r /tmp/server \
    && mkdir /data /socket && chown 10001:10001 /data /socket
COPY --from=nlk /build/src/host/cli/nlk /usr/local/bin/
COPY --from=tailscale /usr/local/bin/tailscale /usr/local/bin/
COPY --from=workbench /build/site /opt/netherlink/site
COPY --from=fonts /fonts /opt/netherlink/site
COPY --from=docs /mcdk /opt/mcdk
COPY LICENSE THIRD_PARTY_NOTICES.md /opt/netherlink/
ENV HOME=/data NLK_HOME=/data PYTHONUNBUFFERED=1
USER 10001:10001
VOLUME /data
HEALTHCHECK --interval=30s --timeout=6s --start-period=20s CMD ["netherlink-server", "healthcheck"]
CMD ["netherlink-server"]

# Everything in one container, for hosting platforms such as Altare (docs/altare.md). The platform may
# run it as any user. Not the default: with compose, Tailscale stays apart from the server.
FROM server AS all-in-one
COPY --from=tailscale /usr/local/bin/tailscaled /usr/local/bin/
ENV ALL_IN_ONE=1 NLK_HOME= HOME=/tmp
