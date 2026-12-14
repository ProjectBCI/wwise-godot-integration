"""Pack the parts of the Wwise SDK the fork's macOS build reads into one archive.

usage: python -I tools/bci_pack_mac_sdk.py <sdk_root> <out_dir>
       e.g. python -I tools/bci_pack_mac_sdk.py H:/WWise/Wwise2025.1.4.9062/SDK <scratchpad>

ProjectBCI (BROKE-301). The paths mirror addons/Wwise/native/SConstruct for
platform=macos. The archive is licensed Audiokinetic content: keep it out of
every git/Perforce tree, and upload it only to the PRIVATE
ProjectBCI/wwise-sdk-ci release that .github/workflows/bci_macos.yml reads.
"""
import os
import sys
import tarfile

PARTS = [
    "include",
    "Mac_Xcode1500/Profile",
    "Mac_Xcode1500/Release",
    "samples/SoundEngine/POSIX",
    "samples/SoundEngine/Common",
    "samples/WwiseProjectDatabase",
    "samples/3rdParty/subprojects/rapidjson",   # SConstruct line 616 (editor: WwiseProjectDatabase)
]


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    sdk, out_dir = sys.argv[1], sys.argv[2]
    # <...>/Wwise2025.1.4.9062/SDK -> "2025.1.4.9062"
    version = os.path.basename(os.path.dirname(os.path.abspath(sdk))).replace("Wwise", "")
    out = os.path.join(out_dir, f"wwise-sdk-{version}-mac.tar.gz")
    for p in PARTS:
        if not os.path.isdir(os.path.join(sdk, p)):
            print("missing:", p)
            return 1
    with tarfile.open(out, "w:gz", compresslevel=6) as tar:
        for p in PARTS:
            tar.add(os.path.join(sdk, p), arcname="SDK/" + p)
    print(out, os.path.getsize(out) // (1024 * 1024), "MB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
