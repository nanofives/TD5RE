"""zi_ini.py set INI SECTION KEY VALUE [...]  |  dump INI > out  |  diff A B
Uses the Win32 Get/WritePrivateProfileString the game itself uses."""
import ctypes, sys, json
K = ctypes.windll.kernel32
def sections(p):
    buf = ctypes.create_unicode_buffer(1 << 16)
    n = K.GetPrivateProfileSectionNamesW(buf, len(buf), p)
    return [s for s in buf[:n].split("\0") if s]
def keys(p, sec):
    buf = ctypes.create_unicode_buffer(1 << 16)
    n = K.GetPrivateProfileStringW(sec, None, "", buf, len(buf), p)
    return [s for s in buf[:n].split("\0") if s]
def get(p, sec, key):
    buf = ctypes.create_unicode_buffer(1024)
    K.GetPrivateProfileStringW(sec, key, "", buf, len(buf), p)
    return buf.value
def dump(p):
    return {f"{s}.{k}": get(p, s, k) for s in sections(p) for k in keys(p, s)}
cmd = sys.argv[1]
if cmd == "set":
    p = sys.argv[2]; a = sys.argv[3:]
    for i in range(0, len(a), 3):
        K.WritePrivateProfileStringW(a[i], a[i + 1], a[i + 2], p)
elif cmd == "dump":
    json.dump(dump(sys.argv[2]), open(sys.argv[3], "w"), indent=0, sort_keys=True)
elif cmd == "diff":
    A, B = json.load(open(sys.argv[2])), json.load(open(sys.argv[3]))
    ch = [(k, A.get(k), B.get(k)) for k in sorted(set(A) | set(B)) if A.get(k) != B.get(k)]
    print(f"{len(A)} -> {len(B)} keys, {len(ch)} changed")
    for k, a, b in ch: print(f"  {k}: {a} -> {b}")
