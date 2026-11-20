# Running and hosting libresearch

## Local

```bash
libresearchd                        # http://127.0.0.1:8087/
libresearchd -p 9000 -s ui.theme=catppuccin-latte
libresearchd -c /etc/libresearch/config.yaml -H 0.0.0.0
libresearchd --check                # validate configuration and exit
kill -HUP $(pidof libresearchd)     # reload; keeps the old config if the new one is invalid
```
The CLI needs no server; `--server`/`LIBRESEARCH_SERVER` makes it use one (shared cache and engine health).

## systemd

`libresearchd --generate-systemd-service` prints a unit that runs this binary (absolute path) with the options given next to it (`-c` made absolute, `-H`, `-p`, `-s`, `-v`); a header comment says where to put it. `--system` makes a system unit (DynamicUser, cache in `/var/cache/libresearch`, hardening, `multi-user.target`).

```bash
# user service
mkdir -p ~/.config/systemd/user
libresearchd --generate-systemd-service -p 8087 > ~/.config/systemd/user/libresearchd.service
systemctl --user daemon-reload && systemctl --user enable --now libresearchd
loginctl enable-linger "$USER"                 # keep running when logged out

# system service
libresearchd --generate-systemd-service --system -c /etc/libresearch/config.yaml \
    | sudo tee /etc/systemd/system/libresearchd.service
sudo systemctl daemon-reload && sudo systemctl enable --now libresearchd

systemctl [--user] reload libresearchd         # SIGHUP: reload configuration
```
Regenerate after moving the binary or changing options. Check a unit with `systemd-analyze [--user] verify FILE`.

## Container and quadlet

```bash
git submodule update --init
make container                                          # localhost/libresearch:latest
install -Dm644 data/libresearch.container ~/.config/containers/systemd/libresearch.container
install -Dm644 data/container-config.yaml ~/.config/libresearch/config.yaml   # binds 0.0.0.0, public
systemctl --user daemon-reload && systemctl --user start libresearch
```
The image runs unprivileged, mounts `~/.config/libresearch` read-only at `/etc/libresearch`, keeps the cache in a volume, has a `/healthz` health check, and supports native modules but not script plugins (no compiler in the image). Use `container-config.yaml`, not `default-config.yaml` (which binds loopback).

## Hosting checklist

1. TLS reverse proxy in front; libresearchd on `127.0.0.1` unless the proxy is remote.
2. `server.public: true` (forces rate limits, Secure cookies, HSTS, image proxy; ignores `safe_fetch.allow_private`; answers to any Host name).
3. `server.base_url: https://search.example.org`; `server.trusted_proxies` = the proxy's address.
4. Tune `rate_limit.*`.
5. API policy: open, `api.require_token: true` + `api.tokens`, or `api.enabled: false`.
6. Keep `privacy.log_queries: false`.
7. Optional: `proxy.list_file` or Tor with `proxy.randomize_credentials` so engines see several addresses.

```yaml
server:
  public: true
  base_url: https://search.example.org
  trusted_proxies: [127.0.0.1/32, "::1/128"]
api:
  require_token: true
  tokens: ["<generate with: openssl rand -hex 24>"]
```

### nginx

```nginx
location / {
    proxy_pass http://127.0.0.1:8087;
    proxy_set_header Host $host;
    proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
    proxy_set_header X-Forwarded-Proto $scheme;
}
```

### Caddy

```
search.example.org {
    reverse_proxy 127.0.0.1:8087
}
```

## Verifying a deployment

```bash
curl -fsS https://search.example.org/healthz
curl -sI https://search.example.org/ | grep -i -e content-security -e strict-transport
curl -fsS -H "Authorization: Bearer $TOKEN" https://search.example.org/api/v1/stats | jq '.engines[] | {id, health: .health.last_state}'
libresearch --server https://search.example.org --token "$TOKEN" search --json -n 3 test
```

## Browser search engine

Every page links `/opensearch.xml` (with suggestions); browsers offer "add search engine". Template: `https://search.example.org/search?q=%s`.
