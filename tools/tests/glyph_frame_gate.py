#!/usr/bin/env python3
"""ADR 0245 phase 2c: glyph sets over the frame channel (version 6), and the
system sources' rescan. Run by glyph_frame_gate.sh, on the mock display.

A session's program, in its session's view and as its own uid:
  - the hello: version 6 is answered OK, 7 refused; a version 5 client's
    GLYPHS line is refused `GLYPHS error <req> EINVAL`;
  - `sets` pages the view's sets by id with the store's generation, and
    the pages together are the HTTP route's listing in that view; `page`
    and `lookup` answer what the HTTP routes answer; a word outside the
    grammar is 400 malformed_query, nothing echoed;
  - `import` of five sealed memfds lands in the peer's own uid's scope (via
    frame), is found in the session's view and not the system view, and
    every version 6 connection of that view is told `GLYPHS changed 0
    <generation>`, the number `sets` then carries; an unsealed memfd, a
    plain file, three descriptors (an own set: 403 glyph_scope) and
    descriptors on another verb are refused;
  - `remove` takes only what a session imported: an administrator's set in
    the uid's scope is 403 to remove and to replace;
  - `rescan` (and POST /v1/fonts/glyphs/rescan) reads the system sources:
    a set read at start is unchanged, a new one imported (via dir, its
    source recorded), one whose directory went is uninstalled, a set
    directory writable by others and a set whose id the administrator
    imported over HTTP are skipped and named;
  - after a restart the frame and dir sets are verified again and loaded.
"""
import fcntl
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

sys.dont_write_bytecode = True
import gate_env  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
FONTS = os.path.join(ROOT, 'assets/fonts')
PORT = (int(os.environ.get('BLIT_GATE_PORT', '19833')) +
        int(os.environ.get('BLIT_GATE_PORT_OFFSET', '0')))
BASE = 'http://127.0.0.1:%d' % PORT
SEALS = fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_GROW | fcntl.F_SEAL_WRITE
PARTS = ['glyphs.manifest', 'glyphs.sig', 'names', 'font', 'licence']
CHECKS = [0]


def fail(why):
    print('GLYPH_FRAME_FAIL %s' % why, file=sys.stderr)
    sys.exit(1)


def check(ok, why):
    if not ok:
        fail(why)
    CHECKS[0] += 1
    print('PASS %s' % why)


def api(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    request = urllib.request.Request(BASE + path, data=data, method=method,
                                     headers={'Content-Type': 'application/json'})
    try:
        with urllib.request.urlopen(request, timeout=30) as response:
            raw = response.read()
            return response.status, (json.loads(raw) if raw else {})
    except urllib.error.HTTPError as error:
        raw = error.read()
        return error.code, (json.loads(raw) if raw else {})


def http_import(scope, set_id, parts):
    """PUT the parts as clients do: the body after 100 Continue."""
    order = ['manifest', 'signature', 'names', 'font', 'licence']
    names = dict(zip(order, PARTS))
    import hashlib
    present = [p for p in order if names[p] in parts]
    header = ' '.join('%s=%d:%s' % (p, len(parts[names[p]]), hashlib.sha256(parts[names[p]]).hexdigest())
                      for p in present)
    body = b''.join(parts[names[p]] for p in present)
    s = socket.create_connection(('127.0.0.1', PORT), timeout=30)
    s.sendall(('PUT /v1/fonts/glyphs/%s/%s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n'
               'Content-Length: %d\r\nX-Blit-Glyph-Parts: %s\r\n\r\n' % (scope, set_id, len(body), header)).encode())
    first = b''
    while b'\r\n\r\n' not in first:
        first += s.recv(65536)
    if first.startswith(b'HTTP/1.1 100'):
        first = first.split(b'\r\n\r\n', 1)[1]
        s.sendall(body)
    rest = first
    while True:
        chunk = s.recv(65536)
        if not chunk:
            break
        rest += chunk
    s.close()
    head, _, text = rest.partition(b'\r\n\r\n')
    return int(head.split()[1]), (json.loads(text) if text else {})


def nerd_codes(prefix, count, skip=0):
    names = json.load(open(os.path.join(FONTS, 'nerd-glyphnames-v3.4.0.json')))
    names.pop('METADATA', None)
    out, seen = [], set()
    for key in sorted(names):
        if not key.startswith(prefix + '-'):
            continue
        name, code = key[len(prefix) + 1:], names[key]['code']
        if code in seen or not name.replace('-', 'a').replace('_', 'a').isalnum() or not name[0].isalnum():
            continue
        seen.add(code)
        out.append((name, code))
    return out[skip:skip + count]


def make_set(sign, secret, directory, set_id, glyphs, release='1.0', font=None):
    """A signed set's five parts in DIRECTORY (by their system-source names);
    returns {part: bytes}."""
    os.makedirs(directory, exist_ok=True)
    os.chmod(directory, 0o755)
    with open(os.path.join(directory, 'names'), 'w') as out:
        json.dump({'format': 'blit-glyph-names', 'release': release, 'licence': 'MIT',
                   'glyphs': {name: {'code': code} for name, code in glyphs}}, out)
    shutil.copy(font or os.path.join(FONTS, 'SymbolsNerdFontMono-Regular.ttf'), os.path.join(directory, 'font'))
    shutil.copy(os.path.join(FONTS, 'licenses/NerdFontsSymbolsOnly-LICENSE.txt'), os.path.join(directory, 'licence'))
    subprocess.run([sign, 'glyphs', secret, set_id[2:], release, os.path.join(directory, 'font'),
                    os.path.join(directory, 'names'), os.path.join(directory, 'licence'), directory],
                   check=True, stdout=subprocess.DEVNULL)
    for name in os.listdir(directory):
        os.chmod(os.path.join(directory, name), 0o644)
    return {p: open(os.path.join(directory, p), 'rb').read() for p in PARTS}


def padded_font(font, size):
    """FONT with one table more, 'zpad', of zero bytes, so the file is SIZE
    bytes (glyph_import_live_gate's): FreeType never reads it, every hash
    and copy does."""
    count = struct.unpack_from('>H', font, 4)[0]
    records = [struct.unpack_from('>4sIII', font, 12 + 16 * t) for t in range(count)]
    data = font[12 + 16 * count:]
    body_at = 12 + 16 * (count + 1)
    records = [(tag, check_sum, offset + 16, length) for tag, check_sum, offset, length in records]
    pad_at = body_at + len(data)
    pad_at += (4 - pad_at % 4) % 4
    records.append((b'zpad', 0, pad_at, size - pad_at))
    out = font[:4] + struct.pack('>H', count + 1) + font[6:12]
    out += b''.join(struct.pack('>4sIII', *r) for r in records) + data
    out += b'\0' * (pad_at - len(out))
    return out + b'\0' * (size - pad_at)


def memfd(data, seal=True):
    fd = os.memfd_create('part', os.MFD_ALLOW_SEALING | os.MFD_CLOEXEC)
    os.write(fd, data)
    if seal:
        fcntl.fcntl(fd, fcntl.F_ADD_SEALS, SEALS)
    return fd


class Client:
    def __init__(self, name, token, version=6):
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.socket.connect('\0' + name)
        token = token.encode()
        self.socket.send(b'BLITFRM1' + struct.pack('<II', version, len(token)) + token)
        self.socket.settimeout(5.0)
        self.hello = self.socket.recv(2048)
        self.changed = []

    def raw(self, line, fds=()):
        if fds:
            socket.send_fds(self.socket, [line.encode()], list(fds))
        else:
            self.socket.send(line.encode())

    def read(self, wait=30.0):
        self.socket.settimeout(wait)
        return self.socket.recv(256 << 10)

    def ask(self, line, fds=(), wait=30.0):
        """The reply to LINE: (status, JSON); `changed` notices met on the
        way are kept."""
        req = line.split()[2]
        self.raw(line, fds)
        for fd in fds:
            os.close(fd)
        deadline = time.time() + wait
        while time.time() < deadline:
            message = self.read(max(0.1, deadline - time.time()))
            head, _, body = message.partition(b'\n')
            words = head.decode().split()
            if words[:2] == ['GLYPHS', 'changed']:
                self.changed.append(int(words[3]))
                continue
            if words[:3] == ['GLYPHS', 'reply', req]:
                check(len(body) == int(words[4]), 'the reply to %r is one message of its stated length' % line)
                return int(words[3]), json.loads(body)
            if words[:3] == ['GLYPHS', 'error', req]:
                return 'error', head.decode()
        fail('no reply to %r' % line)

    def notices(self, wait=1.0):
        try:
            while True:
                message = self.read(wait)
                words = message.decode(errors='replace').split()
                if words[:2] == ['GLYPHS', 'changed']:
                    self.changed.append(int(words[3]))
        except (socket.timeout, BlockingIOError):
            pass
        return self.changed


def wait_for(predicate, why, seconds=15.0):
    deadline = time.time() + seconds
    while time.time() < deadline:
        try:
            value = predicate()
        except OSError:
            value = None
        if value:
            return value
        time.sleep(0.05)
    fail(why)


def main():
    work = tempfile.mkdtemp(prefix='blit-glyph-frame-')
    os.chmod(work, 0o755)
    sign = os.path.join(work, 'blit-sign')
    subprocess.run([os.path.join(ROOT, 'tools/build-tcc.sh'), sign, 'sign'], check=True, stdout=subprocess.DEVNULL)
    keys = os.path.join(work, 'keys')
    os.makedirs(keys)
    os.chmod(keys, 0o755)
    secret = os.path.join(work, 'gate.secret')
    subprocess.run([sign, 'keygen', secret, os.path.join(keys, 'gate-1.pub')], check=True, stdout=subprocess.DEVNULL)
    store = os.path.join(work, 'store')
    os.mkdir(store, 0o700)
    source = os.path.join(work, 'source')
    os.mkdir(source, 0o755)
    os.chmod(source, 0o755)
    make_set(sign, secret, os.path.join(source, 'sd'), 'x-sd', nerd_codes('fa', 2, 10))
    gf = make_set(sign, secret, os.path.join(work, 'gf'), 'x-gf', nerd_codes('fa', 3))
    gh = make_set(sign, secret, os.path.join(work, 'gh'), 'x-gh', nerd_codes('dev', 2))
    env = gate_env.server_env(BLIT_PSF_FONT=os.path.join(FONTS, 'Blit-Terminus16.psf'),
                              BLIT_SETTINGS_PATH=os.path.join(work, 'settings.json'), BLIT_LOGIN_AUTOSTART='0',
                              BLIT_FONT_ROOT=FONTS, BLIT_FONT_LOCAL_ROOT=os.path.join(work, 'local'),
                              BLIT_GLYPH_STORE=store, BLIT_GLYPH_KEYS_DIR=keys, BLIT_GLYPH_SYSTEM_DIRS=source)
    binary = os.environ.get('BLIT_GATE_BINARY', os.path.join(ROOT, 'build/blit/blit-server'))

    def start():
        server = subprocess.Popen([binary, str(PORT)], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wait_for(lambda: api('GET', '/v1/version')[0] == 200, 'the server did not start')
        return server

    def stop(server):
        server.terminate()
        server.wait(timeout=20)

    def installed(set_id, scope='system'):
        sets = api('GET', '/v1/fonts/glyphs')[1]['sets']
        return next((s for s in sets if s['id'] == set_id and s['install']['scope'] == scope), None)

    server = start()
    try:
        # The rescan at start.
        sd = wait_for(lambda: installed('x-sd'), 'the system source was not read at start')
        check(sd['install']['via'] == 'dir' and sd['install']['state'] == 'loaded' and sd['install']['verified'],
              'at start the system source\'s set is imported, via dir, loaded and verified')

        os.makedirs(os.path.join(work, 'run'))
        sid = api('POST', '/v1/terminal-sessions',
                  {'command': '/bin/sh', 'arguments': ['-c', 'env > %s/run/env; sleep 600' % work],
                   'display_id': 'display-1', 'surface': {'width': 40, 'height': 12}})[1]['id']
        wait_for(lambda: 'BLIT_FRAME_TOKEN' in open(os.path.join(work, 'run/env')).read(), 'no frame token')
        child = dict(l.rstrip('\n').split('=', 1) for l in open(os.path.join(work, 'run/env')) if '=' in l)
        name, token = child['BLIT_FRAME_SOCKET'][1:], child['BLIT_FRAME_TOKEN']

        # The hello.
        c = Client(name, token, 6)
        check(c.hello.startswith(b'OK '), 'a version 6 hello is answered OK (%r)' % c.hello[:40])
        check(Client(name, token, 7).hello == b'ERROR 0 EINVAL\n', 'a version 7 hello is refused EINVAL')
        old = Client(name, token, 5)
        check(old.hello.startswith(b'OK '), 'version 5 is still answered OK')
        old.raw('GLYPHS sets 1')
        check(old.read(5).startswith(b'GLYPHS error 1 EINVAL'), 'a version 5 client\'s GLYPHS line is refused EINVAL')

        # sets, paged; the pages are the HTTP listing in the session's view.
        status, first = c.ask('GLYPHS sets 2 limit=5')
        check(status == 200 and len(first['sets']) == 5 and first['more'] is True and
              isinstance(first['generation'], int), 'sets pages five at a time, with the generation')
        ids, after = [], None
        for n in range(20):
            status, page = c.ask('GLYPHS sets %d limit=7%s' % (100 + n, ' after=%s' % after if after else ''))
            ids += [s['id'] for s in page['sets']]
            if not page['more']:
                break
            after = ids[-1]
        http_ids = sorted(s['id'] for s in api('GET', '/v1/fonts/sets?session=%s' % sid)[1]['sets'])
        check(ids == sorted(ids) and ids == http_ids, 'the pages together are GET /v1/fonts/sets in the session\'s '
              'view (%d sets)' % len(ids))
        status, record = c.ask('GLYPHS lookup 3 blit/bluetooth')
        check(status == 200 and record['codepoints'] == ['101006'], 'lookup answers what the HTTP route answers')
        status, page = c.ask('GLYPHS page 4 nerd-fa limit=3')
        check(status == 200 and len(page['names']) == 3 and page['more'] is True, 'page answers a page')
        status, problem = c.ask('GLYPHS lookup 5 Blit/Bluetooth')
        check(status == 400 and problem['code'] == 'malformed_query' and 'Bluetooth' not in json.dumps(problem),
              'a word outside the grammar is 400 malformed_query, nothing echoed')
        status, problem = c.ask('GLYPHS page 20 nerd-fa session=1')
        check(status == 400 and problem['code'] == 'malformed_query',
              'page takes no session= (the view is the connection\'s)')
        status, problem = c.ask('GLYPHS lookup 6 x-none/house')
        check(status == 404 and problem['code'] == 'unknown_set', 'an unknown set is 404')

        # import: the peer's own uid's scope.
        watcher = Client(name, token, 6)
        generation = first['generation']
        fds = [memfd(gf[p]) for p in PARTS]
        status, body = c.ask('GLYPHS import 7 x-gf', fds)
        check(status == 201 and body['scope'] == 'user' and body['uid'] == os.geteuid() and body['verified'],
              'import of five sealed memfds lands in the peer\'s own uid\'s scope (%s %s)' % (status, body))
        entry = installed('x-gf', 'user')
        check(entry and entry['install']['via'] == 'frame' and entry['install']['uid'] == os.geteuid(),
              'GET /v1/fonts/glyphs lists it as the uid\'s, via frame')
        name0 = sorted(n for n, _ in nerd_codes('fa', 3))[0]
        status, found = c.ask('GLYPHS lookup 8 x-gf/%s' % name0)
        code_sys = api('GET', '/v1/fonts/sets/x-gf/%s' % name0)[0]
        check(status == 200 and 0x102000 <= int(found['codepoints'][0], 16) <= 0x10fffd and code_sys == 404,
              'found in the session\'s view (%s), not the system view (%d)' % (found['codepoints'], code_sys))
        status, now = c.ask('GLYPHS sets 9 limit=1')
        seen = watcher.notices()
        check(now['generation'] != generation and now['generation'] in seen and now['generation'] in c.changed,
              'every version 6 connection of the view was told GLYPHS changed with the generation sets carries '
              '(%s, %s)' % (now['generation'], seen))

        # Refusals.
        for label, fds, code in [
                ('an unsealed memfd', [memfd(gh[p], seal=(p != 'font')) for p in PARTS], 'glyph_parts_invalid'),
                ('a plain file', [memfd(gh[p]) for p in PARTS[:3]] +
                 [os.open(os.path.join(work, 'gh/font'), os.O_RDONLY), memfd(gh['licence'])], 'glyph_parts_invalid'),
                ('three descriptors (an own set)', [memfd(gh[p]) for p in PARTS[2:]], 'glyph_scope')]:
            status, problem = c.ask('GLYPHS import 10 x-gh', fds)
            check(status in (400, 403) and problem['code'] == code, '%s is refused %s %s' % (label, status, code))
        status, problem = c.ask('GLYPHS sets 11', [memfd(b'x')])
        check(status == 400 and problem['code'] == 'glyph_parts_invalid', 'descriptors on another verb are refused')

        # remove: only what a session imported.
        code, body = http_import('users/%d' % os.geteuid(), 'x-gh', gh)
        check(code == 201, 'the administrator imports x-gh into the uid\'s scope over HTTP (%d)' % code)
        status, problem = c.ask('GLYPHS remove 12 x-gh')
        check(status == 403 and problem['code'] == 'glyph_scope', 'the session may not remove the administrator\'s set')
        status, problem = c.ask('GLYPHS import 13 x-gh', [memfd(gh[p]) for p in PARTS])
        check(status == 403 and problem['code'] == 'glyph_scope', 'nor replace it')
        status, body = c.ask('GLYPHS remove 14 x-gf')
        status2, again = c.ask('GLYPHS remove 15 x-gf')
        check(status == 200 and body['removed'] and status2 == 404, 'its own set it removes (%d), once (%d)' % (status, status2))

        # rescan.
        status, report = c.ask('GLYPHS rescan 16')
        check(status == 200 and report['unchanged'] == ['x-sd'] and not report['imported'] and
              report['sources'] == [{'path': source, 'read': True}],
              'rescan: the set read at start is unchanged (%s)' % report)
        make_set(sign, secret, os.path.join(source, 'se'), 'x-se', nerd_codes('dev', 3, 5))
        os.makedirs(os.path.join(source, 'open'))
        os.chmod(os.path.join(source, 'open'), 0o777)
        make_set(sign, secret, os.path.join(source, 'gh'), 'x-gh', nerd_codes('dev', 2))
        http_import('system', 'x-gh', gh)
        status, report = c.ask('GLYPHS rescan 17')
        skipped = {os.path.basename(s['path']): s['reason'] for s in report['skipped']}
        se = installed('x-se')
        check(status == 200 and report['imported'] == ['x-se'] and se and se['install']['via'] == 'dir',
              'a new set is imported, via dir (%s)' % report['imported'])
        check('open' in skipped and 'writable' in skipped['open'] and 'gh' in skipped and 'HTTP' in skipped['gh'],
              'a set directory writable by others and an HTTP set\'s id are skipped and named (%s)' % skipped)
        # An imported set whose directory fails a check later is skipped
        # and named, and kept: only a directory that is gone uninstalls.
        os.chmod(os.path.join(source, 'sd'), 0o777)
        status, report = c.ask('GLYPHS rescan 21')
        skipped = {os.path.basename(s['path']): s['reason'] for s in report['skipped']}
        check(status == 200 and 'sd' in skipped and 'x-sd' not in report['removed'] and installed('x-sd'),
              'an imported set whose directory turned writable by others is skipped, named and kept (%s)' % skipped)
        os.chmod(os.path.join(source, 'sd'), 0o755)

        # A rescan asked for while an HTTP upload holds the store, which is
        # then cut short: the rescan still runs and is answered.
        hold = socket.create_connection(('127.0.0.1', PORT), timeout=10)
        hold.sendall(('PUT /v1/fonts/glyphs/system/x-cut HTTP/1.1\r\nHost: x\r\nContent-Length: 300\r\n'
                      'X-Blit-Glyph-Parts: names=100:%s font=100:%s licence=100:%s\r\n\r\n'
                      % ('0' * 64, '0' * 64, '0' * 64)).encode())
        check(hold.recv(100).startswith(b'HTTP/1.1 100'), 'an upload holds the store (100 Continue)')
        c.raw('GLYPHS rescan 22')
        time.sleep(0.3)
        hold.sendall(b'x' * 50)
        hold.close()
        reply = None
        c.socket.settimeout(10)
        deadline = time.time() + 10
        while reply is None and time.time() < deadline:
            try:
                message = c.socket.recv(256 << 10)
            except (socket.timeout, BlockingIOError):
                break
            if message.startswith(b'GLYPHS reply 22 '):
                reply = message
        check(reply is not None and reply.split()[3] == b'200',
              'a rescan asked for during an upload that is cut short still runs and is answered')

        shutil.rmtree(os.path.join(source, 'se'))
        code, report = api('POST', '/v1/fonts/glyphs/rescan')
        check(code == 200 and report['removed'] == ['x-se'] and not installed('x-se'),
              'POST /v1/fonts/glyphs/rescan: a set whose directory went is uninstalled (%s)' % report['removed'])

        # A 16 MiB font over the frame channel never holds the loop (#216):
        # the API answers throughout, and the reply's loop_us is the swap.
        big_font = os.path.join(work, 'big.ttf')
        with open(big_font, 'wb') as out:
            out.write(padded_font(open(os.path.join(FONTS, 'SymbolsNerdFontMono-Regular.ttf'), 'rb').read(),
                                  (16 << 20) - 4096))
        big_parts = make_set(sign, secret, os.path.join(work, 'big'), 'x-big', nerd_codes('fa', 3, 20), font=big_font)
        fds = [memfd(big_parts[p]) for p in PARTS]
        c.raw('GLYPHS import 19 x-big', fds)
        for fd in fds:
            os.close(fd)
        def loop_gap():     # the loop's own, without waiting for a processor (ADR 0250)
            performance = api('GET', '/v1/diagnostics/runtime')[1]['performance']
            return (performance['own'] or performance)['max_loop_gap_ms']
        gap_before = loop_gap()
        worst, asked, reply = 0.0, 0, None
        c.socket.settimeout(0.02)
        deadline = time.time() + 30
        while reply is None and time.time() < deadline:
            t0 = time.time()
            api('GET', '/v1/version')
            worst = max(worst, time.time() - t0)
            asked += 1
            try:
                message = c.socket.recv(256 << 10)
            except (socket.timeout, BlockingIOError):
                continue
            head, _, body = message.partition(b'\n')
            if head.startswith(b'GLYPHS reply 19 '):
                reply = (int(head.split()[3]), json.loads(body))
        gap = loop_gap()
        check(reply and reply[0] == 201 and reply[1]['loop_us'] < 50000 and
              gap < 250 and asked >= 3,
              'a 16 MiB frame import: the API answered %d times meanwhile, the worst in %.1f ms; %d us of it on '
              'the loop, whose own worst gap is %.1f ms (%.1f before)'
              % (asked, worst * 1000, reply[1]['loop_us'] if reply else -1, gap, gap_before))

        # After a restart: the frame and dir sets verified again.
        status, body = c.ask('GLYPHS import 18 x-gf', [memfd(gf[p]) for p in PARTS])
        stop(server)
        server = start()
        gf_entry = wait_for(lambda: installed('x-gf', 'user'), 'x-gf gone after a restart')
        sd_entry = installed('x-sd')
        check(status == 201 and gf_entry['install']['state'] == 'loaded' and gf_entry['install']['via'] == 'frame' and
              sd_entry and sd_entry['install']['state'] == 'loaded' and sd_entry['install']['via'] == 'dir',
              'after a restart the frame set and the dir set are verified again and loaded')
    finally:
        stop(server)
        shutil.rmtree(work, ignore_errors=True)
    print('GLYPH_FRAME_PASS version=6 checks=%d sets=paged+generation lookup=http_same import=peer_uid+changed '
          'refused=unsealed,file,own,stray remove=frame_only rescan=unchanged+imported+removed+skipped '
          'live=16MiB_loop_free restart=loaded'
          % CHECKS[0])


main()
