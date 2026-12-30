#!/bin/sh
# vcpm one-line installer — grabs the prebuilt binary from the rolling
# `latest` release:
#   curl -fsSL https://raw.githubusercontent.com/doctor-amaton/vcpm/main/install.sh | sh
set -e

REPO="doctor-amaton/vcpm"

case "$(uname -s)" in
	Linux) os=linux ;;
	Darwin) os=macos ;;
	*) echo "vcpm: unsupported OS $(uname -s)" >&2; exit 1 ;;
esac

case "$(uname -m)" in
	x86_64) arch=x86_64 ;;
	arm64 | aarch64) arch=arm64 ;;
	*) echo "vcpm: unsupported arch $(uname -m)" >&2; exit 1 ;;
esac

case "$os/$arch" in
	linux/x86_64) asset=vcpm-linux-x86_64 ;;
	macos/arm64) asset=vcpm-macos-arm64 ;;
	*) echo "vcpm: no build for $os/$arch" >&2; exit 1 ;;
esac

dest=/usr/local/bin/vcpm
if [ ! -w /usr/local/bin ]; then
	dest="$HOME/.local/bin/vcpm"
	mkdir -p "$HOME/.local/bin"
fi

curl -fsSL -o "$dest" "https://github.com/$REPO/releases/latest/download/$asset"
chmod +x "$dest"
echo "vcpm installed to $dest"