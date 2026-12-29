#!/usr/bin/env bash
# Cross-build a test zip using the matching CoreELEC release's manifest and the pinned Kodi SDK.
set -euo pipefail
# Local test builds use revision 100. CI starts at 101.
run_number=${GITHUB_RUN_NUMBER:-0}
if [[ ! $run_number =~ ^[0-9]+$ ]]; then
  echo "GITHUB_RUN_NUMBER must be a decimal integer" >&2
  exit 1
fi
revision=$((100 + 10#$run_number))
: "${KODI_INCLUDE:?Set KODI_INCLUDE to the matching Kodi dev-kit include directory}"
id=pvr.dispatcharr-unofficial
line=$(awk '/^  KODI_BRANCH:/ {print $2}' .github/workflows/build.yml)
case "$line" in
  Omega)
    triplet=arm-linux-gnueabihf
    arch=armv7
    version=0.13.12
    digest=90ce944b5eede16afacc4bae4feebdab26bd81887c671903fe0b9367ceac4781
    ;;
  Piers)
    triplet=aarch64-linux-gnu
    arch=aarch64
    version=0.14.12
    digest=fe5c8cc920855ddcc765a4089310a9a534ba9665cf5ee8d4b96c2fa38b8440d9
    ;;
  *) exit 1 ;;
esac
sudo apt-get install -y "g++-$triplet" zip
# Fresh objects, resources and archive even when rebuilding the same revision.
mkdir -p build-arm
out=$(mktemp -d "$PWD/build-arm/stage.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
export OBJ_DIR="$out/obj"
mkdir "$out/$id" "$OBJ_DIR"
url="https://github.com/BruiserBrody17/$id/releases/download/$version-$line/addon-$id-$version-coreelec-$arch.zip"
curl -fsSL --retry 3 "$url" -o "$out/manifest.source"
echo "$digest  $out/manifest.source" | sha256sum -c -
unzip -p "$out/manifest.source" "$id/addon.xml" > "$out/$id/addon.xml"
sed -i -e "s/version=\"$version.1\"/version=\"$version.$revision\"/" \
  -e 's/Client (Unofficial)/Client (Proxy test)/' -e 's#<platform/>#<platform>linux</platform>#' "$out/$id/addon.xml"
grep -F "version=\"$version.$revision\"" "$out/$id/addon.xml"
grep -F "library_linux=\"$id.so.$version\"" "$out/$id/addon.xml"
cp -R "$id/resources" "$out/$id/"
# Link against the same unversioned curl ABI as CoreELEC. The dummy library stays on the runner.
CC="$triplet-gcc" python3 tools/make_curl_link_stub.py "$(cc -print-file-name=libcurl.so)" "$out"
cp -R /usr/include/x86_64-linux-gnu/curl "$out/"
export CXX="$triplet-g++"
deps=build-tests/_deps
flags=(-std=c++17 -O2 -DNDEBUG -fPIC -pthread -I"$KODI_INCLUDE" -I"$deps/json-src/single_include" -I"$deps/pugixml-src/src" -I"$out")
# shellcheck disable=SC2016 # each child bash expands its arguments after xargs appends the source path
printf '%s\0' src/*.cpp "$deps/pugixml-src/src/pugixml.cpp" | xargs -0 -P 3 -n1 bash -c \
  'src=${*: -1}; "$CXX" "${@:1:$#-1}" -c "$src" -o "$OBJ_DIR/$(basename "$src").o"' _ "${flags[@]}"
cd "$out"
so="$id/$id.so.$version"
"$CXX" -shared -pthread -Wl,-z,defs -Wl,-soname,"$id.so.$version" -o "$so" obj/*.o -L. -lcurl -latomic
"$triplet-strip" --strip-unneeded "$so"
"$triplet-readelf" -h -d "$so"
"$triplet-nm" -D "$so" | grep ' ADDON_Create$'
archive="addon-$id-$version.$revision-proxy-$line-$arch.zip"
zip -qr "$archive" "$id"
cd ..
mv -fT -- "$out/$archive" "$archive"
if [[ -n ${GITHUB_OUTPUT:-} ]]; then
  printf 'package=build-arm/%s\n' "$archive" >> "$GITHUB_OUTPUT"
fi
