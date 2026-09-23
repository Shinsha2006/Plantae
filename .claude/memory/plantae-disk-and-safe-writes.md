---
name: plantae-disk-and-safe-writes
description: This machine's disk runs near-full and G: is Google Drive — always write files atomically, never truncate in place.
metadata:
  type: feedback
---

On 2026-09-05 a Python `open(path,'w')` on `G:\My Drive\PROJECTS\YFC\Plantae\Plantae.ino` truncated the file to 0 bytes and then failed with ENOSPC — destroying ~6000 lines of in-progress work in one call.

**Why:** C: had only ~70 MB free and G: is a Google Drive mount backed by the same volume, so a 270 KB write failed after the truncate had already happened. `open(p,'w')` truncates BEFORE writing.

**How to apply:** never write project files by truncating in place. Write to a temp file on the same volume, `flush()` + `os.fsync()`, assert non-zero size, then `os.replace()`. Check free space before large writes. Clearing `%LOCALAPPDATA%\arduino\sketches` (regenerable build cache) freed 234 MB and the drive then reported 10.7 GB — it thrashes when near-full, so readings during pressure are unreliable.

**Recovery that worked:** Arduino's preprocessed `Plantae.ino.cpp` in `%LOCALAPPDATA%\arduino\sketches\<hash>\sketch\` retains `#line N "…ino"` directives for every original line. Rebuilding a dict of `lineno -> content` (last write wins, which discards the auto-generated prototype block) reproduced the source byte-exactly — verified by matching MD5. Preprocessor directives and `R"rawliteral(` blocks survive intact, so this is a full recovery path, not a partial one. Secure that .cpp to another volume BEFORE clearing the cache.

User's Temp folder was 2.4 GB; left alone deliberately — that's their call, not cleanup to do unasked. See [[plantae-build-toolchain]].
