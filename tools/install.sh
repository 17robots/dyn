#!/bin/sh
# Install a prebuilt Dyn SDK on Linux x86_64 or macOS Apple Silicon.
# Verifies the downloaded archive's SHA-256 checksum before installing.
#
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/17robots/dyn/main/tools/install.sh | sh
#   sh install.sh --version 0.1.0-preview.65 --dir "$HOME/.local/opt/dyn"
#   sh install.sh --archive /path/to/dyn.tar.gz --checksums /path/to/SHA256SUMS --dir /tmp/dyn
set -eu

REPO="${DYN_REPO:-17robots/dyn}"
VERSION="${DYN_VERSION:-}"
INSTALL_DIR="${DYN_INSTALL_DIR:-$HOME/.local/opt/dyn}"
BIN_LINK_DIR="${DYN_BIN_DIR:-$HOME/.local/bin}"
LOCAL_ARCHIVE=""
LOCAL_CHECKSUMS=""
NO_LINK=0

usage() {
  cat <<'EOF'
Install a prebuilt Dyn SDK.

Options:
  --version VER       Release version (e.g. 0.1.0-preview.65 or v0.1.0-preview.65)
  --dir PATH          Installation directory (default: ~/.local/opt/dyn)
  --bin-dir PATH      Symlink directory for dyn binary (default: ~/.local/bin)
  --no-link           Do not create a dyn symlink in --bin-dir
  --archive PATH      Install from a local SDK .tar.gz archive (offline mode)
  --checksums PATH    SHA256SUMS file to verify --archive against
  -h, --help          Show this help
EOF
}

require_arg() {
  if [ "$#" -lt 2 ] || [ -z "${2:-}" ]; then
    printf 'error: %s requires a value\n' "$1" >&2
    usage >&2
    exit 1
  fi
}

strip_slashes() {
  val="$1"
  while [ "${#val}" -gt 1 ] && [ "${val%/}" != "$val" ]; do
    val="${val%/}"
  done
  printf '%s' "$val"
}

validate_repo() {
  case "$1" in
    *..*)
      printf 'error: invalid repository: %s\n' "$1" >&2
      exit 1
      ;;
  esac
  if ! printf '%s\n' "$1" | awk '/^[A-Za-z0-9._-]+\/[A-Za-z0-9._-]+$/ { ok=1 } END { exit !ok }'; then
    printf 'error: invalid repository: %s\n' "$1" >&2
    exit 1
  fi
}

validate_version() {
  if ! printf '%s\n' "$1" | awk '/^[0-9]+\.[0-9]+\.[0-9]+([+-][0-9A-Za-z.-]+)?$/ { ok=1 } END { exit !ok }'; then
    printf 'error: invalid version: %s\n' "$1" >&2
    exit 1
  fi
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --version) require_arg "$@"; VERSION="$2"; shift 2 ;;
    --dir) require_arg "$@"; INSTALL_DIR="$2"; shift 2 ;;
    --bin-dir) require_arg "$@"; BIN_LINK_DIR="$2"; shift 2 ;;
    --no-link) NO_LINK=1; shift ;;
    --archive) require_arg "$@"; LOCAL_ARCHIVE="$2"; shift 2 ;;
    --checksums) require_arg "$@"; LOCAL_CHECKSUMS="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) printf 'error: unknown option: %s\n' "$1" >&2; usage >&2; exit 1 ;;
  esac
done

INSTALL_DIR="$(strip_slashes "$INSTALL_DIR")"
if [ -n "$BIN_LINK_DIR" ]; then
  BIN_LINK_DIR="$(strip_slashes "$BIN_LINK_DIR")"
fi

need_cmd() {
  if ! command -v "$1" >/dev/null 2>&1; then
    printf 'error: required command not found: %s\n' "$1" >&2
    exit 1
  fi
}

sha256_file() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print tolower($1)}'
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print tolower($1)}'
  else
    printf 'error: need sha256sum or shasum to verify downloads\n' >&2
    exit 1
  fi
}

fetch() {
  if command -v curl >/dev/null 2>&1; then
    curl -fsSL --proto '=https' --tlsv1.2 "$1" -o "$2"
  elif command -v wget >/dev/null 2>&1; then
    wget --https-only --secure-protocol=TLSv1_2 -qO "$2" "$1"
  else
    printf 'error: need curl or wget to download Dyn\n' >&2
    exit 1
  fi
}

need_cmd tar
need_cmd awk

OS="$(uname -s)"
ARCH="$(uname -m)"
ASSET_SUFFIX=""
case "$OS:$ARCH" in
  Linux:x86_64|Linux:amd64)
    ASSET_SUFFIX="linux-x86_64-glibc2.39.tar.gz"
    ;;
  Darwin:arm64|Darwin:aarch64)
    ASSET_SUFFIX="macos-aarch64.tar.gz"
    ;;
  *)
    if [ -z "$LOCAL_ARCHIVE" ]; then
      printf 'error: no prebuilt SDK for %s/%s; build from source with: python3 tools/build.py host\n' "$OS" "$ARCH" >&2
      exit 1
    fi
    ;;
esac

TMPDIR_WORK="$(mktemp -d "${TMPDIR:-/tmp}/dyn-install.XXXXXX")"
cleanup() { rm -rf "$TMPDIR_WORK"; }
trap cleanup EXIT INT TERM

ARCHIVE_PATH=""
ARCHIVE_NAME=""
CHECKSUMS_PATH=""

if [ -n "$LOCAL_ARCHIVE" ]; then
  if [ ! -f "$LOCAL_ARCHIVE" ]; then
    printf 'error: archive not found: %s\n' "$LOCAL_ARCHIVE" >&2
    exit 1
  fi
  ARCHIVE_PATH="$LOCAL_ARCHIVE"
  ARCHIVE_NAME="$(basename "$LOCAL_ARCHIVE")"
  if [ -n "$LOCAL_CHECKSUMS" ]; then
    CHECKSUMS_PATH="$LOCAL_CHECKSUMS"
  fi
else
  validate_repo "$REPO"
  if [ -z "$VERSION" ]; then
    API_URL="https://api.github.com/repos/$REPO/releases?per_page=1"
    API_JSON="$TMPDIR_WORK/release.json"
    fetch "$API_URL" "$API_JSON"
    VERSION="$(awk '{
      if (match($0, /"tag_name"[[:space:]]*:[[:space:]]*"[^"]+"/)) {
        s = substr($0, RSTART, RLENGTH)
        sub(/.*"tag_name"[[:space:]]*:[[:space:]]*"/, "", s)
        sub(/"$/, "", s)
        print s
        exit
      }
    }' "$API_JSON")"
    if [ -z "$VERSION" ]; then
      printf 'error: could not determine latest Dyn release from %s\n' "$API_URL" >&2
      exit 1
    fi
  fi
  VERSION="${VERSION#v}"
  validate_version "$VERSION"
  TAG="v$VERSION"
  ARCHIVE_NAME="dyn-${VERSION}-${ASSET_SUFFIX}"
  BASE_URL="https://github.com/$REPO/releases/download/$TAG"
  ARCHIVE_PATH="$TMPDIR_WORK/$ARCHIVE_NAME"
  CHECKSUMS_PATH="$TMPDIR_WORK/SHA256SUMS"

  printf 'Downloading Dyn %s (%s)...\n' "$VERSION" "$ARCHIVE_NAME"
  fetch "$BASE_URL/$ARCHIVE_NAME" "$ARCHIVE_PATH"
  if ! fetch "$BASE_URL/SHA256SUMS" "$CHECKSUMS_PATH" 2>/dev/null; then
    printf 'error: could not download SHA256SUMS for %s; refusing unverified install\n' "$TAG" >&2
    exit 1
  fi
fi

if [ -n "$CHECKSUMS_PATH" ]; then
  EXPECTED="$(awk -v target="$ARCHIVE_NAME" '{
    f = $2
    sub(/^\*/, "", f)
    if (f == target || f == ("public/" target)) { print tolower($1); exit }
  }' "$CHECKSUMS_PATH")"
  if [ -z "$EXPECTED" ]; then
    printf 'error: %s not listed in %s\n' "$ARCHIVE_NAME" "$CHECKSUMS_PATH" >&2
    exit 1
  fi
  ACTUAL="$(sha256_file "$ARCHIVE_PATH")"
  if [ "$ACTUAL" != "$EXPECTED" ]; then
    printf 'error: SHA-256 mismatch for %s\n  expected: %s\n  actual:   %s\n' "$ARCHIVE_NAME" "$EXPECTED" "$ACTUAL" >&2
    exit 1
  fi
  printf 'Verified SHA-256 (%s)\n' "$ACTUAL"
fi

STAGE="$TMPDIR_WORK/stage"
mkdir -p "$STAGE"
if tar --version 2>&1 | grep -Eq 'GNU tar|bsdtar|libarchive'; then
  tar -xzf "$ARCHIVE_PATH" --no-same-owner --no-same-permissions -C "$STAGE"
else
  tar -xzf "$ARCHIVE_PATH" -C "$STAGE"
fi

SDK_ROOT="$STAGE/dyn-sdk"
if [ ! -x "$SDK_ROOT/bin/dyn" ]; then
  printf 'error: archive does not contain dyn-sdk/bin/dyn\n' >&2
  exit 1
fi

PARENT_DIR="$(dirname "$INSTALL_DIR")"
mkdir -p "$PARENT_DIR"
BACKUP_DIR=""
if [ -e "$INSTALL_DIR" ]; then
  BACKUP_DIR="$(mktemp -d "$PARENT_DIR/.dyn-install-backup.XXXXXX")"
  mv "$INSTALL_DIR" "$BACKUP_DIR/prev"
fi
if ! mv "$SDK_ROOT" "$INSTALL_DIR"; then
  if [ -n "$BACKUP_DIR" ] && [ -e "$BACKUP_DIR/prev" ]; then
    mv "$BACKUP_DIR/prev" "$INSTALL_DIR"
    rm -rf "$BACKUP_DIR"
  fi
  exit 1
fi
if [ -n "$BACKUP_DIR" ] && [ -e "$BACKUP_DIR" ]; then
  rm -rf "$BACKUP_DIR"
fi

INSTALLED_VERSION="$("$INSTALL_DIR/bin/dyn" version)"
printf 'Installed %s to %s\n' "$INSTALLED_VERSION" "$INSTALL_DIR"

LINKED=0
if [ "$NO_LINK" -eq 0 ] && [ -n "$BIN_LINK_DIR" ]; then
  mkdir -p "$BIN_LINK_DIR"
  ln -sf "$INSTALL_DIR/bin/dyn" "$BIN_LINK_DIR/dyn"
  printf 'Linked %s/dyn -> %s/bin/dyn\n' "$BIN_LINK_DIR" "$INSTALL_DIR"
  LINKED=1
fi

if [ "$LINKED" -eq 1 ]; then
  case ":${PATH:-}:" in
    *":$BIN_LINK_DIR:"*|*":$INSTALL_DIR/bin:"*)
      printf 'Run: dyn version\n'
      ;;
    *)
      printf '\nAdd Dyn to your PATH:\n  export PATH="%s:$PATH"\n' "$BIN_LINK_DIR"
      ;;
  esac
else
  case ":${PATH:-}:" in
    *":$INSTALL_DIR/bin:"*)
      printf 'Run: dyn version\n'
      ;;
    *)
      printf '\nAdd Dyn to your PATH:\n  export PATH="%s/bin:$PATH"\n' "$INSTALL_DIR"
      ;;
  esac
fi
