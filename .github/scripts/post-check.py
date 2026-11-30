#!/usr/bin/env python3
"""Post the build log tail as check-run annotations.

This sandbox/CI environment cannot download Actions log blobs, so the
readable channel is the Check Runs API (annotations). Emits the tail of
the build log as annotation messages on the workflow's head commit.
"""
import json
import os
import sys
import urllib.request


def main() -> int:
    name = sys.argv[1]
    log_path = sys.argv[2]
    status = sys.argv[3] if len(sys.argv) > 3 else "unknown"

    with open(log_path, errors="replace") as f:
        lines = f.read().splitlines()
    tail = lines[-140:]

    chunks: list[str] = []
    cur: list[str] = []
    size = 0
    for line in tail:
        if size + len(line) > 3000 and cur:
            chunks.append("\n".join(cur))
            cur, size = [], 0
        cur.append(line)
        size += len(line) + 1
    if cur:
        chunks.append("\n".join(cur))

    level = "error" if status == "failure" else "notice"
    annotations = [
        {
            "path": "scripts/build-engine-package.sh",
            "start_line": 1,
            "end_line": 1,
            "annotation_level": level,
            "message": chunk[:60000],
        }
        for chunk in chunks[:45]
    ]
    payload = {
        "name": name,
        "head_sha": os.environ["GITHUB_SHA"],
        "status": "completed",
        "conclusion": "failure" if status == "failure" else "success",
        "output": {
            "title": f"{name} ({status})",
            "summary": f"log tail of {len(tail)} lines",
            "annotations": annotations,
        },
    }
    req = urllib.request.Request(
        os.environ["GITHUB_API_URL"]
        + "/repos/"
        + os.environ["GITHUB_REPOSITORY"]
        + "/check-runs",
        data=json.dumps(payload).encode(),
        headers={
            "Authorization": "Bearer " + os.environ["GITHUB_TOKEN"],
            "Accept": "application/vnd.github+json",
        },
    )
    with urllib.request.urlopen(req) as resp:
        print(resp.read().decode()[:300])
    return 0


if __name__ == "__main__":
    sys.exit(main())
