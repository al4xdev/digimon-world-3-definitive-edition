#!/usr/bin/env python3
import hashlib
import json
import mimetypes
import os
import sys
import time
import urllib.error
import urllib.request
import uuid
from pathlib import Path

VT_API = "https://www.virustotal.com/api/v3"
DIRECT_UPLOAD_LIMIT = 32 * 1024 * 1024
MIN_REQUEST_INTERVAL = 16.0
POLL_TIMEOUT_SECONDS = 15 * 60


class VTClient:
    def __init__(self, api_key: str):
        self.api_key = api_key
        self._last_request = 0.0

    def _wait_rate_limit(self) -> None:
        elapsed = time.monotonic() - self._last_request
        if self._last_request > 0 and elapsed < MIN_REQUEST_INTERVAL:
            time.sleep(MIN_REQUEST_INTERVAL - elapsed)

    def request(self, method: str, url: str, data: bytes | None = None, content_type: str | None = None) -> tuple[int, dict]:
        headers = {"x-apikey": self.api_key, "Accept": "application/json"}
        if content_type:
            headers["Content-Type"] = content_type

        for attempt in range(4):
            self._wait_rate_limit()
            req = urllib.request.Request(url, data=data, headers=headers, method=method)
            self._last_request = time.monotonic()
            try:
                with urllib.request.urlopen(req, timeout=180) as resp:
                    body = resp.read().decode("utf-8", errors="replace")
                    return resp.status, (json.loads(body) if body else {})
            except urllib.error.HTTPError as e:
                body = e.read().decode("utf-8", errors="replace")
                if e.code == 404:
                    return 404, {}
                if e.code == 429 and attempt < 3:
                    print(f"VirusTotal rate limit (429), sleeping 65s (attempt {attempt + 1}/4)...", flush=True)
                    time.sleep(65)
                    continue
                if 500 <= e.code < 600 and attempt < 3:
                    print(f"VirusTotal server error ({e.code}), retrying in 20s...", flush=True)
                    time.sleep(20)
                    continue
                raise RuntimeError(f"VirusTotal {method} {url} failed ({e.code}): {body}") from e
            except urllib.error.URLError as e:
                if attempt < 3:
                    print(f"VirusTotal network error ({e}), retrying in 20s...", flush=True)
                    time.sleep(20)
                    continue
                raise RuntimeError(f"VirusTotal {method} {url} network error: {e}") from e

        raise RuntimeError(f"VirusTotal {method} {url} failed after retries")

    def get_file_report(self, sha256: str) -> dict | None:
        status, payload = self.request("GET", f"{VT_API}/files/{sha256}")
        if status == 404:
            return None
        return payload.get("data", {})

    def request_rescan(self, sha256: str) -> str:
        _, payload = self.request("POST", f"{VT_API}/files/{sha256}/analyse")
        return payload["data"]["id"]

    def upload_file(self, path: Path) -> str:
        size = path.stat().st_size
        if size > DIRECT_UPLOAD_LIMIT:
            _, url_payload = self.request("GET", f"{VT_API}/files/upload_url")
            upload_url = url_payload["data"]
        else:
            upload_url = f"{VT_API}/files"

        boundary = f"----vt-{uuid.uuid4().hex}"
        mime = mimetypes.guess_type(path.name)[0] or "application/octet-stream"
        file_bytes = path.read_bytes()
        body = (
            f"--{boundary}\r\n"
            f'Content-Disposition: form-data; name="file"; filename="{path.name}"\r\n'
            f"Content-Type: {mime}\r\n\r\n"
        ).encode("utf-8") + file_bytes + f"\r\n--{boundary}--\r\n".encode("utf-8")

        _, payload = self.request(
            "POST",
            upload_url,
            data=body,
            content_type=f"multipart/form-data; boundary={boundary}",
        )
        return payload["data"]["id"]

    def get_analysis(self, analysis_id: str) -> dict:
        _, payload = self.request("GET", f"{VT_API}/analyses/{analysis_id}")
        return payload.get("data", {})


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def extract_verdict(stats: dict, results: dict) -> tuple[int, int, int, list[str]]:
    malicious = int(stats.get("malicious", 0))
    suspicious = int(stats.get("suspicious", 0))
    undetected = int(stats.get("undetected", 0))
    harmless = int(stats.get("harmless", 0))
    total = malicious + suspicious + undetected + harmless
    flagged = []
    for engine, info in sorted(results.items()):
        cat = info.get("category")
        if cat in ("malicious", "suspicious"):
            label = info.get("result") or cat
            flagged.append(f"{engine}: {label}")
    return malicious, suspicious, total, flagged


def write_summary(rows: list[dict]) -> None:
    lines = [
        "### VirusTotal scan",
        "",
        "| File | Detections | Flagged engines | Report |",
        "| --- | --- | --- | --- |",
    ]
    for r in rows:
        det = f"{r['malicious'] + r['suspicious']}/{r['total']}"
        status = "✅" if (r["malicious"] + r["suspicious"]) == 0 else "❌"
        engines = ", ".join(f"`{e}`" for e in r["flagged"]) if r["flagged"] else "—"
        url = f"https://www.virustotal.com/gui/file/{r['sha256']}"
        lines.append(f"| `{r['name']}` | {status} {det} | {engines} | [VirusTotal]({url}) |")

    md = "\n".join(lines) + "\n"
    print("\n" + md, flush=True)
    summary_path = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary_path:
        with open(summary_path, "a", encoding="utf-8") as f:
            f.write(md)


def main() -> int:
    api_key = os.environ.get("VT_API_KEY", "").strip()
    if not api_key:
        print("VT_API_KEY is not set", file=sys.stderr)
        return 2

    files = [Path(arg) for arg in sys.argv[1:]]
    if not files:
        print("Usage: virustotal_scan.py FILE [FILE ...]", file=sys.stderr)
        return 2

    for f in files:
        if not f.is_file():
            print(f"File not found: {f}", file=sys.stderr)
            return 2

    client = VTClient(api_key)
    pending: dict[str, dict] = {}
    completed: dict[str, dict] = {}

    for path in files:
        digest = sha256_file(path)
        print(f"Checking {path.name} ({path.stat().st_size / (1024 * 1024):.1f} MB, sha256={digest[:12]}...)", flush=True)
        report = client.get_file_report(digest)
        if report is not None:
            attrs = report.get("attributes", {})
            stats = attrs.get("last_analysis_stats", {})
            results = attrs.get("last_analysis_results", {})
            malicious, suspicious, total, flagged = extract_verdict(stats, results)
            if total > 0 and malicious == 0 and suspicious == 0:
                print(f"  Already clean on VirusTotal (0/{total}).", flush=True)
                completed[path.name] = {
                    "name": path.name,
                    "sha256": digest,
                    "malicious": malicious,
                    "suspicious": suspicious,
                    "total": total,
                    "flagged": flagged,
                }
                continue
            print(f"  Existing report has {malicious + suspicious}/{total} detections; requesting fresh rescan...", flush=True)
            analysis_id = client.request_rescan(digest)
        else:
            print("  Not on VirusTotal yet; uploading...", flush=True)
            analysis_id = client.upload_file(path)

        pending[path.name] = {"name": path.name, "sha256": digest, "analysis_id": analysis_id}

    deadline = time.monotonic() + POLL_TIMEOUT_SECONDS
    while pending:
        if time.monotonic() > deadline:
            names = ", ".join(pending.keys())
            print(f"::error::VirusTotal analysis timed out for: {names}", file=sys.stderr)
            return 1
        for name in list(pending.keys()):
            item = pending[name]
            data = client.get_analysis(item["analysis_id"])
            attrs = data.get("attributes", {})
            status = attrs.get("status", "unknown")
            if status == "completed":
                malicious, suspicious, total, flagged = extract_verdict(
                    attrs.get("stats", {}),
                    attrs.get("results", {}),
                )
                print(f"  Completed {name}: {malicious + suspicious}/{total}", flush=True)
                completed[name] = {
                    "name": name,
                    "sha256": item["sha256"],
                    "malicious": malicious,
                    "suspicious": suspicious,
                    "total": total,
                    "flagged": flagged,
                }
                del pending[name]
            else:
                print(f"  Waiting on {name} (status={status})...", flush=True)

    rows = [completed[p.name] for p in files]
    write_summary(rows)

    failed = [r for r in rows if (r["malicious"] + r["suspicious"]) > 0]
    for r in failed:
        engines = ", ".join(r["flagged"])
        print(
            f"::error::{r['name']} flagged on VirusTotal ({r['malicious'] + r['suspicious']}/{r['total']}): {engines} "
            f"(https://www.virustotal.com/gui/file/{r['sha256']})",
            flush=True,
        )
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
