FROM ubuntu:24.04

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY . .
RUN cmake -S . -B /opt/chat-build && cmake --build /opt/chat-build

ENV PATH="/opt/chat-build:${PATH}"
CMD ["stdbuf", "-oL", "server"]
