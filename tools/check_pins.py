# SPDX-License-Identifier: MIT
"""Checks that every download pinned in src/app/components.json is still there
and still the same file.

Setup installs exactly these files and checks each against its SHA-256
(src/app/components.h). When one is gone (mpv-winbuild keeps its builds about a
month), setup falls back to the newest, untested version; when one was replaced
at the same address, setup refuses it (issue #8's mpv). This finds both before
users do: run weekly by .github/workflows/pins.yml, which opens an issue when it
fails.

    python tools/check_pins.py                 # every part
    python tools/check_pins.py mpv reshade     # some of them
    python tools/check_pins.py --report out.md # also write what failed, in Markdown

Each file is downloaded once to work out its hash and nothing is kept. Exit
code 0 when every part matches, 1 when one does not.
"""
import argparse
import hashlib
import json
import os
import sys
import time
import urllib.error
import urllib.request

REPO = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
COMPONENTS = os.path.join(REPO, 'src', 'app', 'components.json')
# reshade.me answers only with a Referer of its own (as setup sends it).
HEADERS = {'User-Agent': 'Glasir-pin-check', 'Referer': 'https://reshade.me/'}
CHUNK = 1 << 20


def fetch(url):
    """(status, sha256, size) of the file at url; status is the HTTP status, or
    an error's text when there was no answer."""
    request = urllib.request.Request(url, headers=HEADERS)
    try:
        with urllib.request.urlopen(request, timeout=60) as response:
            digest = hashlib.sha256()
            size = 0
            while True:
                chunk = response.read(CHUNK)
                if not chunk:
                    break
                digest.update(chunk)
                size += len(chunk)
            return response.status, digest.hexdigest(), size
    except urllib.error.HTTPError as e:
        return e.code, None, None
    except (urllib.error.URLError, TimeoutError, OSError) as e:
        return str(getattr(e, 'reason', e)), None, None


def check(name, pin):
    """None when the part matches its pin, else what is wrong, in words."""
    for attempt in range(2):
        status, sha, size = fetch(pin['url'])
        if status == 200:
            break
        if isinstance(status, int) and status in (404, 410):
            return f'gone: the server answered HTTP {status}'
        time.sleep(10)  # one more try for a server that did not answer
    if status != 200:
        return f'the server answered HTTP {status}' if isinstance(status, int) else f'no answer: {status}'
    if sha != pin['sha256'].lower():
        return f'changed: SHA-256 {sha} (pinned {pin["sha256"]}), {size} bytes (pinned {pin.get("size", "?")})'
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('parts', nargs='*', help='parts to check (default: all)')
    parser.add_argument('--components', default=COMPONENTS, help='components.json to check')
    parser.add_argument('--report', help='write what failed to this file, in Markdown')
    args = parser.parse_args()

    with open(args.components, encoding='utf-8') as f:
        pins = {k: v for k, v in json.load(f).items() if isinstance(v, dict) and 'url' in v}
    unknown = [p for p in args.parts if p not in pins]
    if unknown:
        parser.error(f'not in components.json: {", ".join(unknown)}')

    failed = []
    for name in args.parts or pins:
        pin = pins[name]
        problem = check(name, pin)
        print(f'{name} {pin["version"]}: {problem or "ok"}', flush=True)
        if problem:
            failed.append((name, pin, problem))

    if args.report and failed:
        lines = ['A download pinned in `src/app/components.json` no longer matches.', '',
                 '| Part | Pinned version | Problem |', '|---|---|---|']
        lines += [f'| `{n}` | [{p["version"]}]({p["url"]}) | {why} |' for n, p, why in failed]
        lines += ['', 'Setup falls back to the newest version of a part that is gone, and refuses one '
                  'that changed. To fix it: `Glasir.exe --setup --newest` on a copy of the app folder, '
                  'test with the card, then `python tools/pin_components.py --engine COPY\\engine` '
                  '(README.md, "Making a release").']
        with open(args.report, 'w', encoding='utf-8') as f:
            f.write('\n'.join(lines) + '\n')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
