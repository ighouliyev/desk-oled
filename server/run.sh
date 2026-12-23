#!/bin/sh
# Serve status.json / events.txt / summary.txt behind a bearer token.
# Put DESK_TOKEN=<long random string> into caddy.env (chmod 600).
docker run -d --name desk-status --restart unless-stopped \
  --env-file caddy.env \
  -v "$PWD/Caddyfile:/etc/caddy/Caddyfile:ro" \
  -v "$HOME/.local/share/desk-oled:/data:ro" \
  -p 127.0.0.1:8080:8080 caddy:2-alpine
