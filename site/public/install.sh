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
  restore_payload
  if [ -n "$TMP_DIR" ] && [ -d "$TMP_DIR" ]; then
    rm -rf "$TMP_DIR"
  fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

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

# Only these paths belong to the distribution. Keep unrelated prefix contents in place.
UNITS="share/agni/stdlib share/agni/debug share/licenses/agni lib/agni/vendor bin/agni"
PENDING=""
RECOVERY=""
RETIRED=""

verify_tool() {
  installed_ver=$("$INSTALL_DIR/bin/agni" --version) || err "Installed agni --version failed."
  [ -n "$installed_ver" ] || err "Installed agni returned no version."
}

restore_payload() {
  [ -n "$PENDING" ] || return 0
  printf 'Restoring prior installation. Recovery directory: %s\n' "$RECOVERY" >&2
  for item in $PENDING; do
    target="$INSTALL_DIR/$item"
    incoming="$RECOVERY/new/$item"
    saved="$RECOVERY/old/$item"
    case " $UNITS " in
      *" $item "*)
        if [ ! -e "$incoming" ] && [ -e "$target" ]; then
          mv "$target" "$incoming" || continue
        fi ;;
    esac
    if [ -e "$saved" ] && [ ! -e "$target" ]; then
      mv "$saved" "$target" || printf 'Restore %s manually.\n' "$saved" >&2
    fi
  done
}

check_parents() {
  # The caller selects the prefix. Never follow a link within the prefix.
  for rel in bin share share/agni share/licenses lib lib/agni; do
    path="$1/$rel"
    [ ! -L "$path" ] || err "Refusing linked directory $path."
    if [ -e "$path" ]; then
      [ -d "$path" ] || err "Expected a directory at $path."
    fi
  done
}

place_payload() {
  payload="$1"
  check_parents "$payload"
  [ -x "$payload/bin/agni" ] && [ -f "$payload/bin/agni" ] && [ -s "$payload/bin/agni" ] ||
    err "Missing executable bin/agni."
  [ ! -e "$payload/stdlib" ] || err "Unexpected top-level stdlib."
  [ -z "$(cd "$payload/bin" && find . ! -path . ! -path ./agni -print)" ] ||
    err "Unexpected contents in bin."
  [ -z "$(find "$payload" -type l -print)" ] || err "Unexpected linked payload entry."
  for required in share/agni/stdlib/std/math.agni share/licenses/agni/LICENSE-LLVM.txt \
      lib/agni/vendor/zlib-ng/ARCHIVES; do
    [ -s "$payload/$required" ] || err "Missing $required."
  done
  [ -s "$payload/share/agni/debug/agni.natvis" ] || err "Missing debugger assets."

  case "$INSTALL_DIR" in /*) ;; *) INSTALL_DIR="$PWD/$INSTALL_DIR" ;; esac
  while [ "$INSTALL_DIR" != "/" ] && [ "$INSTALL_DIR" != "${INSTALL_DIR%/}" ]; do
    INSTALL_DIR=${INSTALL_DIR%/}
  done
  [ "$INSTALL_DIR" != "/" ] && [ ! -L "$INSTALL_DIR" ] || err "Invalid or linked install prefix."
  mkdir -p "$INSTALL_DIR"
  INSTALL_DIR=$(cd "$INSTALL_DIR" && pwd -P)
  [ "$INSTALL_DIR" != "/" ] || err "Invalid install prefix."
  check_parents "$INSTALL_DIR"
  legacy=false
  managed=false
  if [ ! -L "$INSTALL_DIR/bin/agni" ] && [ -f "$INSTALL_DIR/bin/agni" ]; then
    if [ ! -L "$INSTALL_DIR/bin/agnic" ] && [ -f "$INSTALL_DIR/bin/agnic" ] &&
        [ ! -L "$INSTALL_DIR/stdlib" ] && [ ! -L "$INSTALL_DIR/stdlib/std" ] &&
        [ -f "$INSTALL_DIR/stdlib/std/math.agni" ] && [ ! -L "$INSTALL_DIR/stdlib/std/math.agni" ]; then
      legacy=true
      managed=true
    elif [ ! -L "$INSTALL_DIR/share/agni/stdlib" ] && [ ! -L "$INSTALL_DIR/share/agni/stdlib/std" ] &&
        [ -f "$INSTALL_DIR/share/agni/stdlib/std/math.agni" ] &&
        [ ! -L "$INSTALL_DIR/share/agni/stdlib/std/math.agni" ]; then
      managed=true
    fi
  fi
  for item in $UNITS; do
    target="$INSTALL_DIR/$item"
    [ ! -L "$target" ] || err "Refusing linked destination $target."
    if [ -e "$target" ]; then
      [ "$managed" = true ] || err "Unrecognized installation. Preserving $target."
      if [ "$item" = bin/agni ]; then
        [ -f "$target" ] || err "Expected file $target."
      else
        [ -d "$target" ] || err "Expected directory $target."
      fi
    fi
  done
  RETIRED=""
  if [ "$legacy" = true ]; then
    for name in agnic fmt-cx crux cruxc; do
      file="$INSTALL_DIR/bin/$name"
      if [ ! -L "$file" ] && [ -f "$file" ]; then
        case "$name" in
          crux) cmp -s "$file" "$INSTALL_DIR/bin/agni" || continue ;;
          cruxc) cmp -s "$file" "$INSTALL_DIR/bin/agnic" || continue ;;
        esac
        RETIRED="$RETIRED bin/$name"
      fi
    done
  fi

  RECOVERY=$(mktemp -d "$INSTALL_DIR/.agni-recovery.XXXXXX")
  for item in $UNITS; do
    parent=${item%/*}
    mkdir -p "$RECOVERY/new/$parent" "$INSTALL_DIR/$parent"
    cp -R "$payload/$item" "$RECOVERY/new/$item"
  done
  for item in $RETIRED $UNITS; do
    target="$INSTALL_DIR/$item"
    PENDING="$item $PENDING"
    if [ -e "$target" ]; then
      mkdir -p "$RECOVERY/old/${item%/*}"
      mv "$target" "$RECOVERY/old/$item"
    fi
    if [ -e "$RECOVERY/new/$item" ]; then
      mv "$RECOVERY/new/$item" "$target"
    fi
  done
  verify_tool
  PENDING=""
  rmdir "$RECOVERY/new/share/agni" "$RECOVERY/new/share/licenses" "$RECOVERY/new/share" \
    "$RECOVERY/new/lib/agni" "$RECOVERY/new/lib" "$RECOVERY/new/bin" "$RECOVERY/new"
  if [ -d "$RECOVERY/old" ]; then
    say "Previous files saved in $RECOVERY/old"
  else
    rmdir "$RECOVERY"
  fi
}

link_tool() {
  linked_dir=""
  [ ! -L "$BIN_LINK_DIR" ] || return 0
  mkdir -p "$BIN_LINK_DIR" 2>/dev/null || return 0
  [ -w "$BIN_LINK_DIR" ] || return 0
  for item in $RETIRED; do
    old_link="$BIN_LINK_DIR/${item##*/}"
    if [ -L "$old_link" ] && [ "$(readlink "$old_link")" = "$INSTALL_DIR/$item" ]; then
      unlink "$old_link"
    fi
  done
  link="$BIN_LINK_DIR/agni"
  if [ -L "$link" ]; then
    [ "$(readlink "$link")" = "$INSTALL_DIR/bin/agni" ] || return 0
  elif [ -e "$link" ]; then
    return 0
  else
    ln -s "$INSTALL_DIR/bin/agni" "$link" || return 0
  fi
  linked_dir="$BIN_LINK_DIR"
}


main() {
  need_cmd uname
  need_cmd tar
  need_cmd awk
  need_cmd sed
  need_cmd find
  need_cmd cmp
  need_cmd readlink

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
    length($1) == 64 && $1 ~ /^[0-9A-Fa-f]+$/ {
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

  place_payload "$extract_dir"
  link_tool
  say ""
  say "Agni installed successfully!"
  say "  Version : $installed_ver"
  say "  Location: $INSTALL_DIR"
  if [ -n "$linked_dir" ]; then
    say "  Symlink: $linked_dir/agni"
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
