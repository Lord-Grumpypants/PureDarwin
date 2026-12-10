{ stdenv
, lib
, darwinCrossToolchain
, nativeLd
, appleSdk
, libSystem
, targetTriple ? "x86_64-apple-darwin20.4"
}:

stdenv.mkDerivation {
  pname = "puredarwin-apfsrw";
  version = "0.1";
  src = ../../../projects/libapfsrw;

  dontConfigure = true;
  dontFixup = true;
  dontStrip = true;

  buildPhase = ''
    runHook preBuild
    export SDK="${appleSdk}/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk"
    cc=${darwinCrossToolchain}/bin/${targetTriple}-clang
    common="-isysroot $SDK -mmacosx-version-min=26.5 -D_DARWIN_C_SOURCE -O2 -std=c99 \
      -Iinclude -Ithird_party/lzfse -Ithird_party/libzbitmap -Ithird_party/utf8proc"

    mkdir -p objs
    for source in \
      src/apfsrw.c \
      src/apfsrw_lzvn.c \
      src/apfsrw_name.c \
      src/apfsrw_punch.c \
      third_party/lzfse/lzvn_decode_base.c \
      third_party/libzbitmap/libzbitmap.c \
      tools/apfsrw.c
    do
      # Preserve the source path: src/apfsrw.c and tools/apfsrw.c
      # otherwise both become objs/apfsrw.o and the CLI object overwrites the library.
      object="objs/$(printf '%s' "$source" | tr '/' '_').o"
      $cc $common -c "$source" -o "$object"
    done

    $cc -isysroot "$SDK" -mmacosx-version-min=26.5 \
      -fuse-ld=${nativeLd}/bin/ld -nostdlib \
      -L${libSystem}/usr/lib \
      -Wl,-dylib_file,/usr/lib/system/libdyld.dylib:${libSystem}/usr/lib/system/libdyld.dylib \
      -Wl,-platform_version,macos,26.5,26.5 \
      objs/*.o -lSystem -o apfsrw
    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall
    install -Dm755 apfsrw "$out/bin/apfsrw"
    runHook postInstall
  '';

  meta = with lib; {
    description = "Native PureDarwin APFS container and volume utility";
    platforms = platforms.unix;
    license = licenses.mit;
  };
}
