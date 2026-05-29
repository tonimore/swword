FROM debian:bookworm-slim AS builder

ENV DEBIAN_FRONTEND=noninteractive
WORKDIR /src

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    pkg-config \
    make \
    gcc \
    libx11-dev \
    libxtst-dev \
    libxi-dev \
    libxkbfile-dev \
    libxkbcommon-dev \
    && rm -rf /var/lib/apt/lists/*

COPY . /src

# Build target is intentionally simple:
# - if a Makefile exists, use it
# - otherwise print a clear message so the project can be added next
RUN if [ -f Makefile ]; then \
        make -j"$(nproc)"; \
    else \
        echo "No Makefile found in /src. Add your utility sources and a Makefile, then rebuild." >&2; \
        exit 1; \
    fi

FROM debian:bookworm-slim AS runtime
ENV DEBIAN_FRONTEND=noninteractive
WORKDIR /app
RUN apt-get update && apt-get install -y --no-install-recommends \
    libx11-6 \
    libxtst6 \
    libxi6 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=builder /src /app

CMD ["/bin/sh"]
