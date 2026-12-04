#!/bin/sh
# Build LAME offline from the shipped archive. Paths are absolute.
set -eu
source_dir=$1
work=$2
libdir=$3
os=$4
compiler=$5
make_cmd=$6
archive=lame-3.100.tar.gz

(
    cd "$source_dir"
    case $os in
        Darwin) shasum -a 256 -c SHA256 ;;
        Linux) sha256sum -c SHA256 ;;
        *) echo "LAME: unsupported build platform: $os" >&2; exit 1 ;;
    esac
)

mkdir -p "$work" "$libdir"
src=$work/lame-3.100
rm -rf "$src"
tar -xzf "$source_dir/$archive" -C "$work"
# Change the libtool target and variable names, not the upstream directories
# or export-symbol list. The ELF SONAME must never match a system LAME.
input=$src/libmp3lame/Makefile.in
sed 's/libmp3lame_la/libbreadmix_lame_la/g; s/libmp3lame\.la/libbreadmix-lame.la/g' \
    "$input" > "$input.tmp"
mv "$input.tmp" "$input"
# Upstream lists this obsolete symbol even though its definition is static.
# Darwin's linker requires every symbol in the export list to exist.
symbols=$src/include/libmp3lame.sym
sed '/^lame_init_old$/d' "$symbols" > "$symbols.tmp"
mv "$symbols.tmp" "$symbols"
(
    cd "$src"
    # Neither optional system assemblers nor the CLI frontend are needed.
    # Don't inherit the outer project's make overrides into upstream make.
    unset MAKEFLAGS MFLAGS MAKEOVERRIDES
    CC="$compiler" CFLAGS=-O2 ./configure --disable-static --enable-shared \
        --disable-frontend --disable-gtktest --disable-nasm \
        --disable-dependency-tracking --disable-maintainer-mode --prefix="$work/install"
    "$make_cmd" -C mpglib
    "$make_cmd" -C libmp3lame
) > "$work/build.log" 2>&1 || { echo "LAME build failed: $work/build.log" >&2; tail -n 35 "$work/build.log" >&2; exit 1; }

case $os in
    Darwin) name=libbreadmix-lame.0.dylib ;;
    Linux) name=libbreadmix-lame.so.0 ;;
esac
tmp=$libdir/$name.tmp
trap 'rm -f "$tmp"' EXIT
cp -L "$src/libmp3lame/.libs/$name" "$tmp"
if [ "$os" = Darwin ]; then
    install_name_tool -id "@rpath/$name" "$tmp"
    codesign --force --sign - "$tmp"
fi
mv -f "$tmp" "$libdir/$name"
