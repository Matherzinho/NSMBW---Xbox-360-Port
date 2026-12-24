#!/bin/bash
# Builds build/xenon/NSMBW360.xex from the translated code (translate.sh) and the port's sources.
#   build.sh         what changed
#   build.sh clean   everything again
set -eu
. "$(dirname "$0")/env.sh"
cd "$ROOT"
export B="$ROOT/build/xenon" XS="$ROOT/build/shaders"
[ "${1:-}" = clean ] && rm -rf "$B"
[ -d generated_nsmbw/build_shards ] || { echo "Run xenon/translate.sh first"; exit 1; }
mkdir -p "$B/o" "$XS"

# Shaders: the general ones and one per material in spec_list.txt.
cp xenon/shaders/* "$XS/"
( cd "$XS" && rm -f gxs[0-9][0-9][0-9].frag && python3 "$ROOT/xenon/tools/gen_spec.py" spec_list.txt . >/dev/null
  L="gx.vert gxt.vert"; for k in "" c l lc; do for i in 1 2 3 4 5 6 7 8; do L="$L gx$i$k.frag"; done; done
  L="$L $(cat gx_spec_names.txt)"; SUM=$(cat $L gx_spec.h | md5sum)
  [ -f gx_shaders.h ] && [ "$(cat .sum 2>/dev/null)" = "$SUM" ] || { python3 "$ROOT/xenon/tools/build_shaders.py" --glslang "$GCC_XSDK/bin/glslang" --output gx_shaders.h $L && echo "$SUM" > .sum; } )

# Two include paths the sources expect.
mkdir -p "$B/inc"; ln -sfn "$ROOT/runtime/third_party/cryptopp" "$B/inc/cryptopp"; ln -sfn "$ROOT/generated_nsmbw" "$B/inc/generated"
TP=$(ls -d runtime/third_party/* | sed 's/^/-I/' | tr '\n' ' ')
INC="-Iruntime/include -Iruntime/include/isa -Iruntime/src -Iruntime/src/hle -Igenerated_nsmbw -I$B/inc -Iaurora-main/include -Iaurora-main \
 -I$IMGUI -I$XXHASH $TP -I$SDL/include -I$XSDK/include -Ixenon/src -I$XS \
 -Igenerated_nsmbw/build_shards/nsmbw_all -Igenerated_nsmbw/build_shards/nsmbw_dispatch -Igenerated_nsmbw/build_shards/nsmbw_registration"
DEF="-Dthread_local= -DNOMINMAX -DTARGET_PC=1 -DAURORA=1 -DAURORA_ENABLE_GX=1 -DCRYPTOPP_DISABLE_ASM -DCRYPTOPP_NO_GLOBAL_BYTE -DMKW_RUNTIME_PRODUCT_NSMBW=1"
export CXX="${T}g++ -std=gnu++20 -mcpu=cell -fno-pic -O2 -w -fpermissive -ffunction-sections -fno-strict-aliasing -ffp-contract=off -include runtime/include/xenon/xenon_compat.h $DEF $INC"
{
  find runtime/src -name '*.cpp' | grep -vE 'hle/net/|settings_overlay|wup028|host_cpu_baseline|controller_mapping_wizard|nsmbw_(button_glyphs|menu_art|menu_draw|options_menu)|/main\.cpp|guest_flat_memory\.cpp|retro_rewind_product|base_product|music_attenuation|ax_effects'
  ls xenon/src/*.cpp projects/nsmbw/native/*.cpp
  ls generated_nsmbw/*.cpp | grep -v data_sections_init   # the game's data is read from the disc's files at run time
  find generated_nsmbw/build_shards -name '*.cpp'
  echo runtime/third_party/pugixml/pugixml.cpp
  for c in cryptlib misc allocate algparam integer nbtheory asn ec2n eccrypto gf2n gf2n_simd polynomi algebra eprecomp \
           queue filters mqueue iterhash sha sha_simd randpool osrng rng rijndael rijndael_simd rdtables modes strciphr \
           hrtimer fips140 pubkey dsa gfpcrypt hex basecode cpu primetab dll ppc_simd; do echo runtime/third_party/cryptopp/$c.cpp; done
} > "$B/cxx.list"
echo "Compiling $(wc -l < "$B/cxx.list") files..."
one() { o="$B/o/$(echo "$1" | tr / _).o"; [ "$o" -nt "$1" ] && return 0; $CXX -c "$1" -o "$o" 2> "$o.err" || { rm -f "$o"; echo "FAILED $1"; head -5 "$o.err"; return 1; }; }
export -f one
xargs -P "$JOBS" -I{} bash -c 'one {}' < "$B/cxx.list"
${T}gcc -mcpu=cell -fno-pic -O2 -w -c runtime/third_party/libco/libco.c -o "$B/o/libco.o"
${T}gcc -mcpu=cell -fno-pic -O2 -w -c "$XXHASH/xxhash.c" -o "$B/o/xxhash.o"

# Link. What only the PC version has (its renderer, network and menus) becomes a stub that returns 0.
cd "$B"
tr / _ < cxx.list | sed 's#.*#o/&.o#' > objs.list; echo o/libco.o >> objs.list; echo o/xxhash.o >> objs.list
A="$GCC_XSDK/powerpc-xsdk-elf/lib"
LIBS="$SDL/build-xsdk/libSDL3.a $XSDK/build/libxsdk.a $A/libstdc++.a $A/libstdc++exp.a $A/libc.a $A/libm.a $(ls "$GCC_XSDK"/lib/gcc/powerpc-xsdk-elf/*/libgcc.a)"
xargs ${T}nm -g --defined-only < objs.list 2>/dev/null | awk 'NF==3{print $3}' | sort -u > defined.txt
${T}nm -g --defined-only $LIBS 2>/dev/null | awk 'NF==3{print $3}' | sort -u > libdefined.txt
xargs ${T}nm -gu < objs.list 2>/dev/null | awk '$1=="U"{print $2}' | sort -u > undefined.txt
comm -23 undefined.txt defined.txt | comm -23 - libdefined.txt | grep -E '^[A-Za-z_][A-Za-z0-9_]*$' | grep -v '^__real_xsdk_' > missing.txt || true
{
  echo ".text"
  i=0
  while read m; do echo ".globl $m"; echo "$m:"; echo " li 3,$i"; echo " b nsmbw_stub_called"; i=$((i+1)); done < missing.txt
  echo ".section .rodata"; echo ".globl nsmbw_stub_names"; echo "nsmbw_stub_names:"
  while read m; do echo " .asciz \"$m\""; done < missing.txt
  echo " .byte 0"
} > stubs.S
cat > stub_call.c <<'END'
extern const char nsmbw_stub_names[];
void xsdk_log_write(const char*, ...);
int strlen(const char*);
static unsigned char seen[16384];
long nsmbw_stub_called(int i) {
  if (i < 16384 && !seen[i]) {
    const char* n = nsmbw_stub_names;
    for (int k = 0; k < i; ++k) n += strlen(n) + 1;
    seen[i] = 1;
    xsdk_log_write("nsmbw360: stub %s", n);
  }
  return 0;
}
END
${T}gcc -mcpu=cell -fno-pic -c stubs.S -o o/stubs.o
${T}gcc -mcpu=cell -fno-pic -O1 -w -c stub_call.c -o o/stub_call.o
echo o/stubs.o >> objs.list; echo o/stub_call.o >> objs.list
${T}g++ -mcpu=cell -fno-pic -static -nostdlib -T $XSDK/src/xsdk.ld @objs.list -o NSMBW360.elf \
  -Wl,--wrap=xsdk_log_write,--wrap=xsdk_log_write_bytes,--wrap=xsdk_log_close -Wl,--start-group $SDL/build-xsdk/libSDL3.a $XSDK/build/libxsdk.a -lstdc++ -lstdc++exp -lc -lm -lgcc -Wl,--end-group
python3 "$XSDK/tools/elf2xex.py" --title-id 0x4E534D57 --title-name "New Super Mario Bros. Wii" NSMBW360.elf NSMBW360.xex
echo "Ready: $B/NSMBW360.xex"
