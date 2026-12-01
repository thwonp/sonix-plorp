#!/bin/sh
# Builds the tailscaled that Sonix Plorp downloads when Tailscale is first
# turned on (src/system/net/tailscale.c): pinned source, pinned Go image,
# GOARCH=mipsle GOMIPS=softfloat, CGO off, so the output is reproducible and
# its SHA-256 can be compiled into the player.
#
# Feature set: userspace networking only - the R1's kernel has no TUN, so no
# osrouter, iptables or DNS manager - and no CLI (the player speaks the
# LocalAPI); plus the outbound HTTP proxy the player's own connections use.
#
#   tools/build-tailscale.sh
#
# Output in ~/.cache/sonix-plorp/tailscale (or $OUT): tailscaled,
# tailscaled-mipsle.gz (the release asset, tag tailscale-$VER) and
# LICENSE-tailscale.md. Needs docker or podman.
set -e
VER=1.104.7
SUM=fa1c922b33d0f6db6b073800d7a62fa84081323d247b21547c63a98ed7ecac14
GO_IMAGE=docker.io/library/golang:1.27.4
O=${OUT:-$HOME/.cache/sonix-plorp/tailscale}
GC=$O/go-cache
W=$O/src
F=$O/tailscale-$VER.tar.gz
KEEP=nattraversal,udptransport,dns,portmapper,ipnbus,health,useroutes,netstack,outboundproxy
RUN=$(command -v docker || command -v podman)

mkdir -p "$O" "$GC"
[ -s "$F" ] || curl -sSfL --max-time 300 -o "$F" "https://github.com/tailscale/tailscale/archive/refs/tags/v$VER.tar.gz"
echo "$SUM  $F" | sha256sum -c --quiet -
rm -rf "$W"
mkdir -p "$W"
tar -C "$W" --strip-components=1 -xzf "$F"
# build_dist.sh stamps the version through cmd/mkversion, which needs a git
# checkout; a release tarball has none, so the same ldflags are given here.
"$RUN" run --rm -v "$W":/src:Z -v "$GC":/gc:Z -e GOMODCACHE=/gc/mod -e GOCACHE=/gc/build \
	-e CGO_ENABLED=0 -e GOOS=linux -e GOARCH=mipsle -e GOMIPS=softfloat -w /src "$GO_IMAGE" sh -c "
set -e
tags=\$(GOOS= GOARCH= GOMIPS= go run ./cmd/featuretags --min --add=$KEEP)
go build -tags=\"\$tags\" -trimpath \
	-ldflags '-w -s -X tailscale.com/version.longStamp=$VER-sonixplorp -X tailscale.com/version.shortStamp=$VER' \
	-o tailscaled ./cmd/tailscaled"
cp "$W/tailscaled" "$O/tailscaled"
gzip -9 -n -c "$O/tailscaled" > "$O/tailscaled-mipsle.gz"
# Its BSD-3 text, then its own list of the Go packages linked in and theirs.
{
	cat "$W/LICENSE"
	echo
	cat "$W/licenses/tailscale.md"
} > "$O/LICENSE-tailscale.md"
rm -rf "$W"
sha256sum "$O/tailscaled"
ls -l "$O/tailscaled-mipsle.gz"
