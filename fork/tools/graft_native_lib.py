"""Put a rebuilt libfnvprobe.so into a copy of an existing APK, leaving every other entry as it is.

Used to keep the custom Java side of the APK that is installed on the phone (picture-in-picture,
save backup) while replacing only the native library. The result is unsigned and unaligned:
run zipalign and apksigner on it afterwards.

    python graft_native_lib.py <base.apk> <libfnvprobe.so> <out.apk>
"""
import sys
import zipfile

LIB = "lib/arm64-v8a/libfnvprobe.so"


def main():
    base, lib, out = sys.argv[1:4]
    with zipfile.ZipFile(base) as source, zipfile.ZipFile(out, "w") as target:
        names = source.namelist()
        if LIB not in names:
            raise SystemExit(f"{base} has no {LIB}")
        for info in source.infolist():
            if info.filename.startswith("META-INF/") and info.filename.rsplit(".", 1)[-1].upper() in ("SF", "RSA", "DSA", "EC", "MF"):
                continue  # old v1 signature files would not match the new contents
            copy = zipfile.ZipInfo(info.filename, date_time=info.date_time)
            copy.external_attr = info.external_attr
            copy.compress_type = info.compress_type
            if info.filename == LIB:
                copy.compress_type = zipfile.ZIP_STORED  # mapped straight from the APK, so stored
                with open(lib, "rb") as handle, target.open(copy, "w", force_zip64=False) as sink:
                    while chunk := handle.read(1 << 20):
                        sink.write(chunk)
            else:
                target.writestr(copy, source.read(info.filename),
                                compress_type=info.compress_type, compresslevel=9)
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
