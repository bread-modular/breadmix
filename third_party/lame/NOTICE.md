# LAME 3.100

BreadMix uses the LAME MP3 encoding library, copyright the LAME project and
its contributors. The library is distributed under the GNU Lesser General
Public License; see `COPYING` (in the archive and extracted alongside this notice
in the distribution) and the copyright and license notices in the source. The complete upstream source archive (`lame-3.100.tar.gz`) and its
`SHA256` are included here. Upstream release:
https://sourceforge.net/projects/lame/files/lame/3.100/lame-3.100.tar.gz/download

`tools/build/lame.sh` (shipped as `build.sh` in the distribution) builds the library from that archive. It changes the generated
library target name to `libbreadmix-lame` to distinguish it from system LAME;
it also removes a stale entry for the private `lame_init_old` symbol from
the export list. No C source is modified. The library is dynamically linked. To rebuild
or replace it with a compatible modified library, run the following in this
notice directory (in a binary distribution, `third_party/lame`). For the
upstream build, use paths without spaces:

```sh
sh build.sh "$PWD" "$PWD/rebuild" "$PWD/replacement" "$(uname -s)" cc make
```

If rebuilding modified source with the script, repack it using the same
archive name and directory layout, then update `SHA256`.

Replace the matching library in the distribution's `lib/` directory with the
result from `replacement/`. Keep the library filename and its ABI; the script
sets the Darwin install name and applies an ad-hoc signature. You may modify
and debug the library and reverse engineer the combination for that purpose
under the terms of the LGPL.
