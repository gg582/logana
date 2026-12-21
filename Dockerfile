FROM debian:trixie-slim AS build-env

WORKDIR /app

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
       build-essential \
       cmake \
       git \
       libssl-dev \
       libcurl4-openssl-dev \
       libexpat1-dev \
       libnghttp2-dev \
       libsqlite3-dev \
       make \
       pkg-config \
       zlib1g-dev \
       npm \
       nodejs \
       python3 \
       sqlite3 \
       unzip \
       wget \
       ca-certificates \
    && rm -rf /var/lib/apt/lists/*

COPY . .

ARG SKIP_CWIST_REBUILD=0
RUN if [ "$SKIP_CWIST_REBUILD" = "1" ] && [ -x bin/logana-engine ]; then \
      echo "Reusing prebuilt bin/logana-engine and .deps/cwist"; \
    else \
      rm -rf obj bin/logana-engine && \
      make -C lib/libttak clean && \
      ([ ! -d .deps/cwist ] || make -C .deps/cwist clean) && \
      make; \
    fi

WORKDIR /app/web
RUN npm install
RUN npm run build

FROM debian:trixie-slim

WORKDIR /app

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
       libcurl4t64 \
       libexpat1 \
       libnghttp2-14 \
       nodejs \
       sqlite3 \
       gdb \
       procps \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build-env /app /app

ENV NODE_ENV=production
ENV PORT=23345
ENV LOGANA_CONFIG=/etc/logana/collect.ini
ENV LOGANA_ENGINE_PORT=24445

EXPOSE 23345 24445/tcp 24445/udp

RUN chmod +x /app/entrypoint.sh

CMD ["/app/entrypoint.sh"]
