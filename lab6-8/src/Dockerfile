FROM ubuntu:26.04

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake libzmq3-dev strace && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY . .
RUN cmake -S . -B /tmp/lab678 && cmake --build /tmp/lab678

CMD ["/tmp/lab678/lab678"]
