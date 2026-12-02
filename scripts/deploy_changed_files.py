"""List the release files whose bytes on the LAN server differ from the local manifest.

Used by deploy_release.sh. Arguments:
    1: local manifest.json (written by make_release_manifest.ps1)
    2: text file with the output of `sha256sum` run on the server, one "hash  ./path" per line

Prints one path per line, with forward slashes (tar -T reads a backslash as an escape),
for every manifest file that is missing on the server or has another sha256 there.
Exit code 0 on success, even when nothing differs. Any error is a non-zero exit, so the
caller never mistakes "the comparison crashed" for "nothing changed".
"""
import json
import sys


def main() -> int:
    manifest_path, remote_sums_path = sys.argv[1], sys.argv[2]
    have = {}
    with open(remote_sums_path, encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            line = raw.rstrip("\r\n")
            # "<64 hex><space><space or *><path>"
            if len(line) < 67:
                continue
            path = line[66:]
            if path.startswith("./"):
                path = path[2:]
            have[path] = line[:64].lower()
    with open(manifest_path, encoding="utf-8-sig") as fh:
        files = json.load(fh)["files"]
    if not files:
        print("manifest lists no files", file=sys.stderr)
        return 3
    out = sys.stdout
    out.reconfigure(encoding="utf-8", newline="\n")
    for entry in files:
        path = entry["path"].replace("\\", "/")
        if have.get(path) != entry["sha256"].lower():
            out.write(path + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
