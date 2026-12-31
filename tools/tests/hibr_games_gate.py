#!/usr/bin/env python3
"""A game in a window, with nothing standing in for anything but the game:
the installed Hibr's desktop in a Blit session on the mock display,
blit-compositor as that desktop starts it, Xwayland, and two X programs of
one family (x_game_client: a launcher, and a game it starts).

  hibr_games_gate.py COMPOSITOR GAME HIBR SESSION_SCRIPT [MODULES]

Each half's own gates have a stand-in for the other, and passed while this
did not work (2026-12-26): hold dropped the pictures of a young session, X
gave the hand's motion to the window used last, and a game that let the
pointer go had it elsewhere than the screen. What is checked:
  - the game comes in front of its launcher, and the first click lands in it;
  - its lock: the hand's motion from where the game puts the pointer;
  - another window in front, the pointer used there, and back without a
    click: the motion is the game's again;
  - one of the desktop's own windows in front, and another workspace, longer
    than a click or a key counts for, and back without either: the motion is
    the game's again, also when it asks only then (Gitea #240; Hibr from the
    version FORGETS_NOT names);
  - minimized: X says Iconic and hidden; shown again: as before, the motion too;
  - full screen on and off, twice;
  - the cursor shown again: the screen's pointer is where the game left it,
    and the next motion goes on from there;
  - the game closed: the launcher has the focus, and no lock is left.
Nothing of the owner's desktop is touched: HOME, TMPDIR and every XDG
directory are the gate's own, and no HIBR_* reaches the desktop."""
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
import frame_input_gate as fg  # noqa: E402

COMPOSITOR, GAME, HIBR, SESSION = (os.path.abspath(p) for p in sys.argv[1:5])
MODULES = os.path.abspath(sys.argv[5]) if len(sys.argv) > 5 and sys.argv[5] else ''
VERSION = tuple(int(n) for n in os.environ.get('HIBR_GAMES_VERSION', '0').split('.'))
KEY_LEFTALT, KEY_DOWN = 56, 108
KEY_1, KEY_2 = 2, 3
LAUNCHER, PLAYED = 1, 2     # the desktop's window ids, in the order they open
FORGETS_NOT = (0, 99, 640)  # the Hibr that remembers a game was played in when the person comes back
GESTURE_S = 2.0             # how long a press or a key counts for with Hibr (DT_PTRGESTMS)


class Program:
    """An x_game_client, driven through a FIFO: it is a child of the family's
    shell, not of this gate."""

    def __init__(self, path):
        self.path = path
        os.mkfifo(path + '.in')
        self.pipe = None

    def open(self):
        self.pipe = open(self.path + '.in', 'w')

    def said(self):
        return open(self.path + '.out').read() if os.path.exists(self.path + '.out') else ''

    def tell(self, line):
        before = self.said().count('GAME did ')
        self.pipe.write(line + '\n')
        self.pipe.flush()
        fg.wait_for(lambda: self.said().count('GAME did ') > before, 'the program did not do %r' % line)
        return self.said()


class Joint:
    def __init__(self, work):
        self.work = work
        self.server = fg.Server(19877 + fg.OFFSET, self.sub('server'))
        self.control = os.path.join(work, 'ctl')
        keep = {k: v for k, v in os.environ.items() if k in ('PATH', 'LANG', 'LC_ALL', 'USER', 'LOGNAME')}
        env = dict(keep, HOME=self.sub('home'), TMPDIR=work, XDG_RUNTIME_DIR=work, SHELL='/bin/sh',
                   XDG_CONFIG_HOME=work + '/config', XDG_STATE_HOME=work + '/state', XDG_DATA_HOME=work + '/data',
                   XDG_CACHE_HOME=work + '/cache', DBUS_SESSION_BUS_ADDRESS='', DT_CTL='1',
                   DT_CTLPATH=self.control, DT_NATBIN=COMPOSITOR, DT_LOG=work + '/desktop.log')
        if MODULES:
            env['HIBR_MODPATH'] = MODULES
        script = os.path.join(work, 'desktop.sh')
        with open(script, 'w') as out:
            out.write('unset HIBR_HOLD DT_SUPERVISED DT_RESTORE LD_PRELOAD\n')
            out.writelines("export %s='%s'\n" % pair for pair in env.items())
            out.write("exec '%s' '%s' 2>'%s/desktop.err'\n" % (HIBR, SESSION, work))
        self.session = self.server.api('POST', '/v1/terminal-sessions',
                                       {'command': '/bin/sh', 'arguments': [script], 'display_id': 'display-1',
                                        'surface': {'width': 128, 'height': 48}})['id']
        self.server.focus(self.session)

    def sub(self, name):
        path = os.path.join(self.work, name)
        os.mkdir(path)
        return path

    def ask(self, **request):
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(5)
            s.connect(self.control)
            s.sendall(json.dumps(request).encode() + b'\n')
            answer = b''
            while not answer.endswith(b'\n'):
                part = s.recv(65536)
                if not part:
                    break
                answer += part
        return json.loads(answer)

    def window(self, number):
        return next((w for w in self.ask(op='windows')['windows'] if w['id'] == number), None)

    def front(self, number):
        fg.wait_for(lambda: (self.window(number) or {}).get('focused'), 'window %d did not come in front' % number)

    def compositor_log(self):
        path = self.work + '/state/hibr/compositor.log'
        return open(path, errors='replace').read() if os.path.exists(path) else ''

    def locked(self):
        return self.server.locked(self.session)

    def hand(self, dx, dy):
        self.server.inject({'kind': 'pointer_relative', 'dx': dx, 'dy': dy})

    def pointer_to(self, x, y):
        self.server.inject({'kind': 'pointer_motion', 'x': x, 'y': y})

    def click(self):
        for down in (True, False):
            self.server.inject({'kind': 'pointer_button', 'button': 0, 'pressed': down})

    def route(self, number):
        """The live route's last mapping: window NUMBER's picture as drawn."""
        for r in self.server.input(self.session)['routes']:
            if r['image'] & 0xff == number and r['state'] == 'live':
                return r
        return None

    def mine(self):
        """Every process with this gate's TMPDIR: the held desktop, the
        compositor and Xwayland belong to init, not to this gate."""
        mark = ('TMPDIR=%s\0' % self.work).encode()
        found = []
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                if mark in open('/proc/%s/environ' % pid, 'rb').read() and int(pid) != os.getpid():
                    found.append(int(pid))
            except OSError:
                pass
        return found

    def stop(self):
        # The held desktop is init's, and its title has written over what
        # mine() reads: it is ended by its own name.
        subprocess.run([HIBR, '-c', 'mod load pty; mod load term; mod load hold; hold kill desktop'],
                       env=dict({'PATH': os.environ['PATH'], 'TMPDIR': self.work, 'HOME': self.work},
                                **({'HIBR_MODPATH': MODULES} if MODULES else {})),
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
        try:
            self.server.api('DELETE', '/v1/terminal-sessions/%s' % self.session)
        except OSError:
            pass
        self.server.stop()
        for sign in (signal.SIGTERM, signal.SIGKILL):
            for pid in self.mine():
                try:
                    os.kill(pid, sign)
                except OSError:
                    pass
            end = time.time() + 3
            while self.mine() and time.time() < end:
                time.sleep(0.05)


def motion_is_the_games(joint, game, when):
    """The hand moves the game's pointer on from where the game put it, as a
    game does all the time while it is played: so it is until it has its lock."""
    def playing():
        joint.hand(1, 1)
        game.tell('warp 400 300')
        return joint.locked()
    fg.wait_for(playing, lambda: 'no lock %s: %s; the pointer %s; %s; %r' % (
        when, joint.server.input(joint.session), joint.server.pointer(), joint.ask(op='windows'), game.said()[-300:]))
    game.tell('warp 400 300')
    time.sleep(0.15)            # what was on its way before the warp
    game.tell('warp 400 300')
    heard = len(game.said())
    for _ in range(3):
        joint.hand(4, 0)
        time.sleep(0.05)
    want = ['404,300', '408,300', '412,300']
    fg.wait_for(lambda: [m for m in re.findall(r'GAME motion (\S+)', game.said()[heard:]) if m != '400,300'] == want
                or '412,300' in game.said()[heard:],
                lambda: '%s the hand does not move the game\'s pointer: %r' % (when, game.said()[heard:]))


def back_from_the_desktop(joint, game, work):
    """Away from the game to what is no program's window, and back by the
    desktop, with no press and no key since: the game, which let the pointer
    go when it lost the focus, asks again."""
    def key(*codes):
        for code in codes:
            joint.server.inject({'kind': 'key', 'code': code, 'value': 1})
        for code in reversed(codes):
            joint.server.inject({'kind': 'key', 'code': code, 'value': 0})
    folder = os.path.join(work, 'home', 'folder')
    os.makedirs(folder)
    for way in ('Files', 'workspace'):
        if way == 'Files':
            joint.ask(op='open', target=folder)
        else:
            key(KEY_LEFTALT, KEY_2)
        fg.wait_for(lambda: not joint.window(PLAYED)['focused'], '%s: the game was not left' % way)
        game.tell('arrow')
        if way == 'workspace':
            key(KEY_LEFTALT, KEY_1)
            joint.front(PLAYED)
        time.sleep(GESTURE_S + 0.5)
        if way == 'Files':
            joint.ask(op='focus', id=PLAYED)
            joint.front(PLAYED)
        game.tell('blank')
        motion_is_the_games(joint, game, 'back from %s' % way)
    for number in (LAUNCHER, PLAYED):       # Files behind them both again
        joint.ask(op='focus', id=number)
        joint.front(number)


def play(joint, work):
    fg.wait_for(lambda: os.path.exists(joint.control), 'the desktop did not start', 40)
    fg.wait_for(lambda: 'Xwayland ready on' in joint.compositor_log(), 'Xwayland is not ready', 40)
    display = re.search(r'Xwayland ready on (:\d+)', joint.compositor_log()).group(1)
    launcher, game = Program(os.path.join(work, 'launcher')), Program(os.path.join(work, 'game'))
    family = os.path.join(work, 'family.sh')
    with open(family, 'w') as out:
        out.write("'%s' <'%s.in' >'%s.out' 2>&1 &\nwhile [ ! -e '%s/go' ]; do sleep 0.1; done\n"
                  "'%s' <'%s.in' >'%s.out' 2>&1 &\nwait\n"
                  % (GAME, launcher.path, launcher.path, work, GAME, game.path, game.path))
    env = {k: v for k, v in os.environ.items() if k != 'LD_PRELOAD' and not k.startswith(('BLIT_', 'HIBR_'))}
    subprocess.run(['setsid', '-f', 'sh', family], env=dict(env, DISPLAY=display, TMPDIR=work), check=True)
    launcher.open()
    joint.front(LAUNCHER)
    open(os.path.join(work, 'go'), 'w').close()
    game.open()
    joint.front(PLAYED)

    # The first motion and click, in a session a few seconds old.
    def over_the_game():        # a hand that moves until the game is drawn
        joint.pointer_to(499, 360)
        joint.pointer_to(500, 360)
        return (joint.route(PLAYED) or {}).get('pointer', {}).get('over')
    fg.wait_for(over_the_game, lambda: 'the pointer is not over the game: %s' % joint.server.input(joint.session))
    drawn = joint.route(PLAYED)['pointer']['draw']
    at = lambda sx, sy: (float(int(sx * drawn[2] / 800 + 0.5)), float(int(sy * drawn[3] / 600 + 0.5)))
    joint.click()
    x, y = (500 - drawn[0]) * 800 // drawn[2], (360 - drawn[1]) * 600 // drawn[3]
    fg.wait_for(lambda: 'GAME did state at %d,%d' % (x, y) in game.tell('state'), 'the pointer is not at %d,%d in the game' % (x, y))

    game.tell('blank')
    motion_is_the_games(joint, game, 'at first')

    joint.ask(op='focus', id=LAUNCHER)
    joint.front(LAUNCHER)
    fg.wait_for(lambda: not joint.locked(), 'the lock outlived the game\'s focus')

    def over_the_launcher():    # entering is not a motion to X: moving on is
        joint.pointer_to(699, 600)
        time.sleep(0.02)
        joint.pointer_to(700, 600)
        return 'GAME motion' in launcher.said()
    fg.wait_for(over_the_launcher, 'the pointer is not the launcher\'s')
    joint.ask(op='focus', id=PLAYED)
    joint.front(PLAYED)
    motion_is_the_games(joint, game, 'after another window')    # without a click
    remembers = VERSION >= FORGETS_NOT
    if remembers:
        back_from_the_desktop(joint, game, work)

    for code in (KEY_LEFTALT, KEY_DOWN):
        joint.server.inject({'kind': 'key', 'code': code, 'value': 1})
    for code in (KEY_DOWN, KEY_LEFTALT):
        joint.server.inject({'kind': 'key', 'code': code, 'value': 0})
    fg.wait_for(lambda: joint.window(PLAYED)['hidden'], 'alt-down did not minimize the game')
    fg.wait_for(lambda: 'GAME state 3 _NET_WM_STATE_HIDDEN' in game.tell('state'), 'X does not say it is minimized')
    joint.ask(op='focus', id=PLAYED)
    joint.front(PLAYED)
    fg.check(not joint.window(PLAYED)['hidden'], 'the game did not come back')
    fg.wait_for(lambda: game.tell('state').rstrip().splitlines()[-2] == 'GAME state 1 _NET_WM_STATE_FOCUSED',
                'X does not say it is back')
    motion_is_the_games(joint, game, 'after minimizing')

    for _ in range(2):
        for ask, state in (('full', 'GAME state 1 _NET_WM_STATE_FULLSCREEN _NET_WM_STATE_FOCUSED'),
                           ('unfull', 'GAME state 1 _NET_WM_STATE_FOCUSED')):
            game.tell(ask)
            fg.wait_for(lambda: game.tell('state').rstrip().splitlines()[-2] == state, '%s was not done' % ask)
            time.sleep(1.1)     # Blit asks the desktop once a second at most
    placed = []
    for left in ((250, 120), (0, 0), (613, 47)):
        game.tell('blank')
        motion_is_the_games(joint, game, 'before the cursor is shown')
        game.tell('warp %d %d' % left)
        game.tell('arrow')
        fg.wait_for(lambda: not joint.locked(), 'the lock outlived the hidden cursor')
        want = (drawn[0] + at(*left)[0], drawn[1] + at(*left)[1])
        fg.wait_for(lambda: joint.server.pointer() == want,
                    lambda: 'the game left its pointer at %s, %s on the screen; it is at %s: %s; %s'
                    % (left, want, joint.server.pointer(), joint.server.input(joint.session),
                       [l for l in joint.compositor_log().splitlines() if 'lock' in l or 'let the' in l][-8:]))
        placed.append('%d,%d' % left)
    fg.check(not re.search(r'INPUT error|route for window \d+ ended', joint.compositor_log()),
             'an input route was lost on the way:\n' + joint.compositor_log()[-2000:])

    game.pipe.close()
    fg.wait_for(lambda: joint.window(PLAYED) is None, 'the closed game is still a window')
    joint.front(LAUNCHER)
    fg.check(not joint.locked(), 'a lock is left after the game')
    launcher.pipe.close()
    return ('game=in-front,first-click motion=exact(first,after-another-window,%safter-minimizing) '
            'minimized=Iconic+hidden,back fullscreen=2 left-at=%s closed=launcher-in-front'
            % ('from-Files,from-a-workspace,' if remembers else '', ';'.join(placed)))


def main():
    fg.TAG = 'HIBR_GAMES'
    # Short: a socket's path holds 107 bytes.
    work = tempfile.mkdtemp(prefix='hg', dir='/tmp')
    joint = None
    try:
        joint = Joint(work)
        print('HIBR_GAMES_PASS %s' % play(joint, work))
    except SystemExit:
        for name in ('state/hibr/compositor.log', 'desktop.log', 'desktop.err'):
            path = os.path.join(work, name)
            if os.path.exists(path):
                print('--- %s\n%s' % (name, open(path, errors='replace').read()[-3000:]), file=sys.stderr)
        raise
    finally:
        if joint:
            joint.stop()
        shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    main()
