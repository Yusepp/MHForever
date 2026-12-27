FROM alpine:3.20 AS build
RUN apk add --no-cache g++
WORKDIR /src
COPY tools/cloud_save/server.cpp tools/cloud_save/server.cpp
COPY launcher/native/cloud/bundle.cpp launcher/native/cloud/bundle.hpp launcher/native/cloud/
COPY launcher/native/cloud/sync.cpp launcher/native/cloud/sync.hpp launcher/native/cloud/
COPY launcher/native/cloud/http.cpp launcher/native/cloud/http.hpp launcher/native/cloud/
COPY launcher/native/hash.cpp launcher/native/hash.hpp launcher/native/
COPY launcher/native/json.cpp launcher/native/json.hpp launcher/native/
RUN g++ -O2 -std=c++20 -pthread -Ilauncher/native \
    tools/cloud_save/server.cpp \
    launcher/native/cloud/bundle.cpp \
    launcher/native/cloud/sync.cpp \
    launcher/native/cloud/http.cpp \
    launcher/native/hash.cpp \
    launcher/native/json.cpp \
    -o /mhf-cloud-server

FROM alpine:3.20
RUN apk add --no-cache libstdc++ libgcc
COPY --from=build /mhf-cloud-server /usr/local/bin/mhf-cloud-server
VOLUME /data
EXPOSE 8480
ENTRYPOINT ["/usr/local/bin/mhf-cloud-server"]
