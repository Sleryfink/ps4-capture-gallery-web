#!/usr/bin/env python3
"""Download a small sample of REAL captures from the PS4 for local demo/screenshots.

Usage:
    python3 tools/demo_fixtures.py [PS4_IP]
Downloads into ./fixtures/ (gitignored): latest thumbnails + photos for a
few games, plus the smallest few clips. Local demo hosts point
PS4_FS_PREFIX at ./fixtures, so nothing on the console is copied or changed.
"""
import ftplib
import os
import sys

PS4 = sys.argv[1] if len(sys.argv) > 1 else "192.168.1.106"
BASE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fixtures")
BASE = os.path.abspath(BASE)

ftp = ftplib.FTP()
ftp.connect(PS4, 2121, timeout=30)
ftp.login("anonymous", "anonymous")


def lst(path):
    try:
        ftp.cwd(path)
        return [n if n.startswith("/") else path.rstrip("/") + "/" + n
                for n in ftp.nlst() if n not in (".", "..")]
    except Exception:
        return []


def size_of(remote):
    d, n = remote.rsplit("/", 1)
    ftp.cwd(d)
    return ftp.size(n) or 0


def dl(remote):
    local = BASE + remote
    os.makedirs(os.path.dirname(local), exist_ok=True)
    if os.path.exists(local) and os.path.getsize(local) > 0:
        return os.path.getsize(local)
    d, n = remote.rsplit("/", 1)
    ftp.cwd(d)
    with open(local, "wb") as f:
        ftp.retrbinary("RETR " + n, f.write, blocksize=131072)
    return os.path.getsize(local)


def walk_files(root, ext):
    out = []
    for game in lst(root):
        for folder in lst(game):
            for f in lst(folder):
                if f.lower().endswith(ext):
                    out.append(f)
    return sorted(out, reverse=True)


# Photos: latest 12 (full + thumbnail)
photos = walk_files("/user/av_contents/photo/NPXS20001", ".jpg")[:12]
for p in photos:
    dl(p)
    t = "/user/av_contents/thumbnails/photo/NPXS20001/" + p.split("/NPXS20001/", 1)[1] + ".jpg"
    try:
        dl(t)
    except Exception:
        pass
    print("photo", os.path.basename(p))

# Videos: 6 smallest clips that have thumbnails
vids = walk_files("/user/av_contents/video/NPXS20001", ".mp4")
vids.sort(key=lambda p: size_of(p))
picked = 0
for v in vids:
    if picked >= 6:
        break
    t = "/user/av_contents/thumbnails/video/NPXS20001/" + v.split("/NPXS20001/", 1)[1] + ".jpg"
    try:
        dl(t)
    except Exception:
        continue
    dl(v)
    print("clip ", round(size_of(v) / 1e6, 1), "MB", os.path.basename(v))
    picked += 1

ftp.quit()
print("done →", BASE)
