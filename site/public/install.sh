#!/bin/sh
# Agni toolchain installer for Linux and macOS
# Usage: curl -fsSL https://agnilang.org/install.sh | sh
# Optional environment variables:
#   AGNI_VERSION     - specific version (e.g. 0.5.0 or v0.5.0); defaults to latest
#   AGNI_INSTALL_DIR - install directory; defaults to ~/.local/share/agni
#   AGNI_BIN_DIR     - symlink directory; defaults to ~/.local/bin
#   AGNI_REPO        - GitHub repo owner/name; defaults to willramanand/agni

set -eu

REPO="${AGNI_REPO:-willramanand/agni}"
INSTALL_DIR="${AGNI_INSTALL_DIR:-$HOME/.local/share/agni}"
BIN_LINK_DIR="${AGNI_BIN_DIR:-$HOME/.local/bin}"

TMP_DIR=""
cleanup() {
  if [ -n "$TMP_DIR" ] && [ -d "$TMP_DIR" ]; then
    rm -rf "$TMP_DIR"
  fi
}
trap cleanup EXIT INT TERM

say() {
  printf '%s\n' "$*"
}

err() {
  printf 'error: %s\n' "$*" >&2
  exit 1
}

need_cmd() {
  command -v "$1" >/dev/null 2>&1 || err "Required command '$1' was not found in PATH."
}

download_file() {
  url="$1"
  dest="$2"
  if command -v curl >/dev/null 2>&1; then
    curl --fail --silent --show-error --location --proto '=https' --proto-redir '=https' \
      --retry 3 -o "$dest" "$url"
  elif command -v wget >/dev/null 2>&1; then
    wget -qO "$dest" "$url"
  else
    err "Neither 'curl' nor 'wget' is available to download release files."
  fi
}

resolve_latest_tag() {
  api_url="https://api.github.com/repos/$REPO/releases/latest"
  if command -v curl >/dev/null 2>&1; then
    tag=$(curl -fsSL -H "Accept: application/vnd.github+json" -A "agni-installer" "$api_url" 2>/dev/null \
      | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1 || true)
    if [ -n "$tag" ]; then
      printf '%s' "$tag"
      return 0
    fi
    eff=$(curl -fsSLI -o /dev/null -w '%{url_effective}' "https://github.com/$REPO/releases/latest" 2>/dev/null || true)
    case "$eff" in
      */tag/*)
        printf '%s' "${eff##*/tag/}"
        return 0
        ;;
    esac
  elif command -v wget >/dev/null 2>&1; then
    tag=$(wget -qO- "$api_url" 2>/dev/null \
      | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1 || true)
    if [ -n "$tag" ]; then
      printf '%s' "$tag"
      return 0
    fi
  fi
  err "Could not determine latest Agni release tag from $REPO. Set AGNI_VERSION and retry."
}

compute_sha256() {
  file="$1"
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$file" | awk '{print tolower($1)}'
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$file" | awk '{print tolower($1)}'
  elif command -v openssl >/dev/null 2>&1; then
    openssl dgst -sha256 "$file" | awk '{print tolower($NF)}'
  else
    err "No SHA-256 tool found (tried sha256sum, shasum, openssl)."
  fi
}

detect_target() {
  os_raw=$(uname -s)
  arch_raw=$(uname -m)

  case "$os_raw" in
    Linux) os="linux" ;;
    Darwin) os="macos" ;;
    *) err "Unsupported OS '$os_raw'. Windows users should run install.ps1." ;;
  esac

  case "$arch_raw" in
    x86_64|amd64) arch="x64" ;;
    arm64|aarch64) arch="arm64" ;;
    *) err "Unsupported CPU architecture '$arch_raw'." ;;
  esac

  printf '%s-%s' "$os" "$arch"
}

main() {
  need_cmd uname
  need_cmd tar
  need_cmd awk
  need_cmd sed

  target=$(detect_target)

  if [ -n "${AGNI_VERSION:-}" ]; then
    raw_ver="$AGNI_VERSION"
  else
    raw_ver=$(resolve_latest_tag)
  fi

  version=${raw_ver#v}
  [ -n "$version" ] || err "Resolved Agni version is empty."
  tag="v$version"

  asset_name="agni-${version}-${target}.tar.gz"
  base_url="https://github.com/${REPO}/releases/download/${tag}"
  asset_url="${base_url}/${asset_name}"
  sums_url="${base_url}/SHA256SUMS.txt"

  TMP_DIR=$(mktemp -d "${TMPDIR:-/tmp}/agni-install.XXXXXX")
  archive_path="$TMP_DIR/$asset_name"
  sums_path="$TMP_DIR/SHA256SUMS.txt"
  extract_dir="$TMP_DIR/extracted"

  say "Downloading Agni $tag ($asset_name)..."
  download_file "$asset_url" "$archive_path"
  download_file "$sums_url" "$sums_path"

  say "Verifying SHA-256 checksum..."
  expected=$(awk -v name="$asset_name" '
    $1 ~ /^[0-9A-Fa-f]{64}$/ {
      f = $2
      sub(/^\*/, "", f)
      if (f == name) {
        print tolower($1)
        exit
      }
    }
  ' "$sums_path")

  [ -n "$expected" ] || err "SHA256SUMS.txt does not contain an entry for $asset_name."
  actual=$(compute_sha256 "$archive_path")
  if [ "$actual" != "$expected" ]; then
    err "SHA-256 mismatch for $asset_name (expected $expected, got $actual)."
  fi

  say "Extracting to $INSTALL_DIR..."
  mkdir -p "$extract_dir"
  tar -xzf "$archive_path" -C "$extract_dir"

  [ -f "$extract_dir/bin/agni" ] || err "Archive layout error: bin/agni missing in $asset_name."

  mkdir -p "$INSTALL_DIR"
  for subdir in bin stdlib lib share; do
    if [ -d "$extract_dir/$subdir" ]; then
      rm -rf "$INSTALL_DIR/$subdir"
      cp -R "$extract_dir/$subdir" "$INSTALL_DIR/$subdir"
    fi
  done
  chmod +x "$INSTALL_DIR"/bin/* 2>/dev/null || true

  linked_dir=""
  if mkdir -p "$BIN_LINK_DIR" 2>/dev/null && [ -w "$BIN_LINK_DIR" ]; then
    for tool in agni agnic fmt-cx; do
      if [ -f "$INSTALL_DIR/bin/$tool" ]; then
        ln -sf "$INSTALL_DIR/bin/$tool" "$BIN_LINK_DIR/$tool"
      fi
    done
    linked_dir="$BIN_LINK_DIR"
  fi

  installed_ver=$("$INSTALL_DIR/bin/agni" --version 2>/dev/null || printf 'agni %s' "$version")
  say ""
  say "Agni installed successfully!"
  say "  Version : $installed_ver"
  say "  Location: $INSTALL_DIR"
  if [ -n "$linked_dir" ]; then
    say "  Symlinks: $linked_dir/agni, $linked_dir/agnic"
  fi

  check_dir="${linked_dir:-$INSTALL_DIR/bin}"
  case ":${PATH:-}:" in
    *":$check_dir:"*) ;;
    *)
      say ""
      say "Add Agni to your PATH by adding this line to your shell profile (~/.bashrc, ~/.zshrc, or ~/.profile):"
      say "  export PATH=\"$check_dir:\$PATH\""
      ;;
  esac

  say ""
  say "Next steps:"
  say "  agni new hello && cd hello && agni run"
  say "  agni upgrade    # update to newer releases anytime"
}

main "$@"
