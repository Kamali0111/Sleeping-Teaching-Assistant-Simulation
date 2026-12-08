FROM debian:bookworm-slim

RUN apt-get update \
    && apt-get install -y --no-install-recommends build-essential ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY . .

RUN make -C backend

ENV PORT=8081
EXPOSE 8081

CMD ["sh", "-c", "./backend/sleeping-ta-server \"${PORT:-8081}\""]
