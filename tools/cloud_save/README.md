# MHForever Cloud Save Server

Tiny self-hosted save-sync server (zero database, plain filesystem vaults, atomic rename writes, Bearer token auth).
Works on Linux ARM64 (Orange Pi / Raspberry Pi) and x64.

## Quick start (native binary)

```bash
g++ -O2 -std=c++20 -pthread -Ilauncher/native \
    tools/cloud_save/server.cpp \
    launcher/native/cloud/bundle.cpp \
    launcher/native/cloud/sync.cpp \
    launcher/native/cloud/http.cpp \
    launcher/native/hash.cpp \
    launcher/native/json.cpp \
    -o mhf-cloud-server

./mhf-cloud-server --init --data /var/lib/mhf-cloud
./mhf-cloud-server --bind 100.124.144.95:8480 --data /var/lib/mhf-cloud --keep 20
```

Paste the server URL (`http://100.124.144.95:8480`) and generated token into **MHForever → Settings → Cloud Save**.

## systemd

Copy `mhf-cloud-server` to `/usr/local/bin/`, edit `--bind` in `deploy/mhf-cloud.service`, then:

```bash
sudo useradd -r -s /sbin/nologin mhf-cloud
sudo mkdir -p /var/lib/mhf-cloud && sudo chown mhf-cloud:mhf-cloud /var/lib/mhf-cloud
sudo -u mhf-cloud /usr/local/bin/mhf-cloud-server --init --data /var/lib/mhf-cloud
sudo cp deploy/mhf-cloud.service /etc/systemd/system/
sudo systemctl enable --now mhf-cloud
```

## Docker / Podman

```bash
cd tools/cloud_save/deploy
docker compose run --rm mhf-cloud --init --data /data
docker compose up -d
```

## Multi-user vaults

Add one token per line to `<data>/tokens` (lines starting with `#` are ignored). Each token maps to its own isolated vault under `<data>/vaults/<sha256(token)>/`.
