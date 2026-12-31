#!/usr/bin/env python3
"""Measures every table of a folder for Loudness, without anyone playing.

    python3 loudness-scan.py TABLES [--vpx PROGRAM] [options]

Loudness learns the level of a table while it is played: the first game of a table is the one where the sound moves
to its place. This script plays that first game for you, on every table found under TABLES: a player added to the
script of the table inserts coins, starts a game, launches the ball and flips, for two minutes. The measurements VPX
wrote are then put where your VPX reads them (<table>.loudness.ini, in the user folder of the table), so each table
plays at the right level from its first second.

Your own settings are used: your VPinballX.ini, the settings file of each table, your ROMs with their volume as you
set it, your AltSound and PuP packs. Nothing of yours is changed but that one file per table: each table is played
in a work folder (small files copied, large ones linked), with a copy of your settings in which Loudness is on, DOF
is off and the sound goes nowhere. Scores, credits and audits of the played games stay in the work folder.

A table that already has its measurements is skipped, so the scan can be stopped (Ctrl+C) and started again: it goes
on where it was. Count about two and a half minutes per table. The report (loudness-scan.tsv) has one line per table;
a table that could not be measured is not tried again (unless --retry) and the log of its game is kept next to the
report, in loudness-scan-logs.

Needs Python 3.8 or later and a build of Visual Pinball X with Loudness. Works on Linux, macOS and Windows.
"""
import argparse
import datetime
import os
import re
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time

# Folders of a table that are not needed to play it
SKIPPED = {'medias', 'cache', 'autosave'}
# Folders VPX and PinMAME write into: they are copied, so the played games leave your own files alone
WRITTEN = {'user', 'nvram', 'cfg', 'hi', 'memcard', 'sta', 'diff', 'inp', 'snap', 'ini'}
# Folders whose content is sorted with the two rules above
SORTED = {'pinmame', 'vpinmame'}
# Files of a table folder larger than this are linked instead of copied (the table itself aside)
LINK_OVER = 16 << 20
# Time given to a table to load and to close, on top of the game
GRACE = 180
# Sources made of clips of very different levels: a short game hears too few of them to tell how far such a source
# may be turned up. A game of half an hour on a PuP pack ended at +1 dB where its first 30 seconds said +17 dB
CLIP_SOURCES = {'PUP'}
DEFAULT_TARGET = -28.0

PLAYER = r'''

' ---- Added by loudness-scan.py: a player
Dim BotAt, BotStep, BotStill, BotKey(4), BotUp(4), BotLast : BotAt = 0 : BotStep = 0 : BotStill = 0 : BotLast = 0
Sub BotPress(i, k, ms)
	If BotUp(i) = 0 Then BotKey(i) = k : BotUp(i) = GameTime + ms : %(t)s_KeyDown k
End Sub
Sub BotTick()
	If GameTime < BotAt Then Exit Sub
	BotAt = GameTime + 15
	If GameTime > %(end)s Then QuitPlayer 2 : Exit Sub
	On Error Resume Next
	Dim b, i, w, h, lane, moving : w = %(t)s.Width : h = %(t)s.Height : lane = False : moving = False
	For i = 0 To 4
		If BotUp(i) > 0 And GameTime >= BotUp(i) Then BotUp(i) = 0 : %(t)s_KeyUp BotKey(i)
	Next
	For Each b In GetBalls
		If Abs(b.VelX) + Abs(b.VelY) > 1.5 Then moving = True
		If b.X > w * 0.86 And b.Y > h * 0.55 And Abs(b.VelY) < 0.3 Then lane = True
		If b.Y > h * 0.83 And b.Y < h * 0.945 And b.VelY > 0.5 And b.Z < 60 And b.X < w * 0.86 Then
			If b.X < w * 0.49 Then BotPress 1, LeftFlipperKey, 160
			If b.X > w * 0.40 Then BotPress 2, RightFlipperKey, 160
		End If
	Next
	If moving Then BotLast = GameTime
	If lane Then BotStill = BotStill + 1 Else BotStill = 0
	If BotStill > 60 Then BotStill = 0 : BotPress 3, PlungerKey, 800
	Select Case BotStep
		Case 0 : If GameTime > 9000 Then BotPress 0, AddCreditKey, 150 : BotStep = 1
		Case 1 : If GameTime > 10000 Then BotPress 0, AddCreditKey, 150 : BotStep = 2
		Case 2 : If GameTime > 11500 Then BotPress 0, StartGameKey, 200 : BotStep = 3 : BotLast = GameTime
		Case 3 : If GameTime > BotLast + 12000 Then BotPress 0, AddCreditKey, 150 : BotPress 3, PlungerKey, 800 : BotStep = 4
		Case 4 : If GameTime > BotLast + 13500 Then BotPress 0, StartGameKey, 200 : BotStep = 3 : BotLast = GameTime
	End Select
End Sub
'''


class Skip(Exception):
    """This table cannot be measured: the reason goes to the report."""


# ---- The script of a table, with a player

def add_player(script, seconds):
    """Returns the script of a table with a player that presses the keys a person would press, and closes VPX after
    SECONDS of game time. Raises Skip when the script has nothing to call the player from."""
    s = script.replace('\r\n', '\n')
    key_down = re.search(r'^[ \t]*(?:(?:Public|Private)[ \t]+)?Sub[ \t]+(\w+)_KeyDown[ \t]*\(', s, re.M | re.I)
    if not key_down:
        raise Skip('its script handles no key')
    args = {'t': key_down[1], 'end': 1000 * seconds}
    if re.search(r'PinMAMETimer|vpmInit|LoadVPM', s, re.I):
        # A table driven by PinMAME: core.vbs calls MotorCallback about 1000 times per second
        old = re.search(r'^[ \t]*Set[ \t]+MotorCallback[ \t]*=[ \t]*GetRef[ \t]*\([ \t]*"(\w+)"[ \t]*\)', s, re.M | re.I)
        s = re.sub(r'^([ \t]*Set[ \t]+MotorCallback[ \t]*=[ \t]*GetRef[ \t]*\([ \t]*")\w+', r'\1BotMotor', s, flags=re.M | re.I)
        s += PLAYER % args
        s += 'Sub BotMotor() : %sBotTick : End Sub\n' % (old[1] + ' : ' if old else '')
        if not old:
            s += 'Set MotorCallback = GetRef("BotMotor")\n'
    else:
        # No PinMAME (an original table): every timer of the script calls the player, which does nothing more often
        # than every 15 ms
        def call(m):
            head, rest = m[1], m[2]
            if rest.strip() and not rest.lstrip().startswith("'"):
                return head + ' : BotTick' + (rest if rest.lstrip().startswith(':') else ' : ' + rest)  # Sub on one line
            return head + rest + '\nBotTick'
        s, n = re.subn(r'^([ \t]*(?:(?:Public|Private)[ \t]+)?Sub[ \t]+\w+_Timer\b[ \t]*(?:\([^)\n]*\))?)([^\n]*)$', call, s, flags=re.M | re.I)
        if not n:
            raise Skip('its script has no timer to play from')
        s += PLAYER % args
    return s.replace('\n', '\r\n')


def rom_of(script):
    m = re.search(r'^[ \t]*(?:Const[ \t]+)?cGameName[ \t]*=[ \t]*"([^"]+)"', script, re.M | re.I)
    return m[1].lower() if m else None


# ---- Files: the work folder

def is_link(path):
    return os.path.islink(path) or (hasattr(os.path, 'isjunction') and os.path.isjunction(path)) or _is_reparse(path)


def _is_reparse(path):
    if os.name != 'nt':
        return False
    try:
        return bool(os.lstat(path).st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT)
    except OSError:
        return False


def remove_tree(path):
    """Removes a work folder. Links are removed as links: what they point to is yours and is never touched."""
    if not os.path.lexists(path):
        return
    if is_link(path):
        try:
            os.unlink(path)
        except OSError:
            os.rmdir(path)  # A folder link on Windows
        return
    if not os.path.isdir(path):
        try:
            os.unlink(path)
        except PermissionError:
            os.chmod(path, stat.S_IWRITE)
            os.unlink(path)
        return
    for name in os.listdir(path):
        remove_tree(os.path.join(path, name))
    os.rmdir(path)


def link_dir(src, dst):
    """A folder that is only read: linked, or copied where no link can be made."""
    try:
        os.symlink(src, dst, target_is_directory=True)
        return
    except (OSError, NotImplementedError):
        pass
    if os.name == 'nt':
        try:
            import _winapi
            _winapi.CreateJunction(src, dst)  # Needs no privilege, unlike a symbolic link
            return
        except (ImportError, OSError):
            pass
    shutil.copytree(src, dst)


def link_file(src, dst):
    """A large file that is only read: linked, or copied where no link can be made."""
    for make in (os.symlink, os.link):
        try:
            make(src, dst)
            return
        except (OSError, NotImplementedError):
            pass
    shutil.copyfile(src, dst)


def hard_copy(src, dst):
    """The table itself: VPX finds the other files of a table next to it, so it must really be in the work folder. A
    hard link costs nothing where the work folder is on the same disk as the table."""
    try:
        os.link(src, dst)
    except (OSError, NotImplementedError):
        shutil.copyfile(src, dst)


def copy_written(src, dst, only=None):
    """A folder that VPX or PinMAME writes into: copied. ONLY keeps the files whose name starts with it."""
    os.makedirs(dst, exist_ok=True)
    for e in os.scandir(src):
        d = os.path.join(dst, e.name)
        if e.is_dir():
            copy_written(e.path, d, only)
        elif not e.name.lower().endswith('.loudness.ini') and (only is None or e.name.lower().startswith(only)):
            shutil.copyfile(e.path, d)


def mirror_pinmame(src, dst, rom=None):
    """The PinMAME folder of a table, or the one shared by all the tables: what is written is copied (for a shared
    folder, only the files of this ROM), the rest is linked."""
    os.makedirs(dst, exist_ok=True)
    for e in os.scandir(src):
        d = os.path.join(dst, e.name)
        if os.path.lexists(d):
            continue
        if e.is_dir():
            if e.name.lower() in WRITTEN:
                copy_written(e.path, d, rom)
            else:
                link_dir(e.path, d)
        elif e.stat().st_size > LINK_OVER:
            link_file(e.path, d)
        else:
            shutil.copyfile(e.path, d)


def mirror_table(table, dst):
    """Builds in DST what VPX needs to play TABLE as it is played from its own folder."""
    src = os.path.dirname(table)
    name = os.path.basename(table)
    stem = os.path.splitext(name)[0].lower()
    others = [os.path.splitext(e.name)[0].lower() + '.' for e in os.scandir(src)
              if e.is_file() and e.name.lower().endswith('.vpx') and e.name != name]
    os.makedirs(dst)
    for e in os.scandir(src):
        low = e.name.lower()
        d = os.path.join(dst, e.name)
        if e.is_dir():
            if low in SKIPPED:
                continue
            if low == 'user' and others:
                _copy_shared_user(e.path, d, stem, others)  # Shared by many tables: only what is this table's, and what is nobody's
            elif low in WRITTEN:
                copy_written(e.path, d)
            elif low in SORTED:
                mirror_pinmame(e.path, d)
            else:
                link_dir(e.path, d)
        elif e.name == name:
            hard_copy(e.path, d)
        elif low.endswith(('.log', '.vpx')) or (not low.startswith(stem + '.') and any(low.startswith(o) for o in others)):
            continue  # Logs, the other tables of the folder and their files
        elif e.stat().st_size > LINK_OVER:
            link_file(e.path, d)
        else:
            shutil.copyfile(e.path, d)


def _copy_shared_user(src, dst, stem, others):
    os.makedirs(dst, exist_ok=True)
    for e in os.scandir(src):
        low = e.name.lower()
        if e.is_file() and not low.endswith('.loudness.ini') and (low.startswith(stem + '.') or not any(low.startswith(o) for o in others)):
            shutil.copyfile(e.path, os.path.join(dst, e.name))


# ---- Settings

def set_ini(text, section, key, value):
    """Sets KEY of SECTION in the text of a settings file, adding what is missing."""
    lines = text.split('\n')
    start = next((i for i, line in enumerate(lines) if line.strip() == '[%s]' % section), None)
    if start is None:
        return text.rstrip('\n') + '\n\n[%s]\n%s = %s\n' % (section, key, value)
    for i in range(start + 1, len(lines)):
        if lines[i].startswith('['):
            break
        if re.match(r'\s*%s\s*=' % re.escape(key), lines[i]):
            lines[i] = '%s = %s' % (key, value)
            return '\n'.join(lines)
    lines.insert(start + 1, '%s = %s' % (key, value))
    return '\n'.join(lines)


def get_ini(text, section, key):
    inside = False
    for line in text.split('\n'):
        if line.startswith('['):
            inside = line.strip() == '[%s]' % section
        elif inside:
            m = re.match(r'\s*%s\s*=\s*(.*?)\s*$' % re.escape(key), line)
            if m:
                return m[1]
    return ''


def default_prefs():
    if sys.platform == 'darwin':
        return os.path.expanduser('~/Library/Application Support/VPinballX/10.9')
    if os.name == 'nt':
        return os.path.join(os.environ.get('APPDATA', ''), 'VPinballX', '10.9')
    return os.path.join(os.environ.get('XDG_DATA_HOME') or os.path.expanduser('~/.local/share'), 'VPinballX', '10.9')


def find_vpx():
    names = ['VPinballX_BGFX', 'VPinballX_GL', 'VPinballX', 'VPinballX_BGFX64.exe', 'VPinballX_GL64.exe', 'VPinballX64.exe']
    places = [os.path.expanduser('~/Visual_Pinball'), os.path.dirname(os.path.dirname(os.path.abspath(__file__)))]
    if sys.platform == 'darwin':
        for base in ['/Applications', os.path.expanduser('~/Applications'), os.path.expanduser('~/Visual_Pinball')]:
            for app in ('VPinballX_BGFX', 'VPinballX_GL'):
                places.append(os.path.join(base, app + '.app', 'Contents', 'MacOS'))
    for place in places:
        for name in names:
            if os.path.isfile(os.path.join(place, name)):
                return os.path.join(place, name)
    for name in names:
        found = shutil.which(name)
        if found:
            return found
    return None


def app_folder(vpx):
    """The folder VPX calls its own: where a settings file may sit next to the program."""
    folder = os.path.dirname(os.path.abspath(vpx))
    if sys.platform == 'darwin' and folder.endswith(os.path.join('Contents', 'MacOS')):
        return os.path.join(os.path.dirname(folder), 'Resources')
    return folder


# ---- VPX

def vpx_running():
    """Whether a Visual Pinball X is running: somebody may be playing."""
    try:
        if os.name == 'nt':
            out = subprocess.run(['tasklist', '/FO', 'CSV', '/NH'], capture_output=True, text=True, timeout=30).stdout
            return any(line.lower().startswith('"vpinballx') for line in out.splitlines())
        out = subprocess.run(['ps', '-A', '-o', 'comm='], capture_output=True, text=True, timeout=30).stdout
        return any(os.path.basename(line.strip()).lower().startswith('vpinballx') for line in out.splitlines())
    except (OSError, subprocess.SubprocessError):
        return False


class Scan:
    def __init__(self, args):
        self.args = args
        self.vpx = os.path.abspath(args.vpx)
        self.child = None
        self.stopped = False
        self.work = tempfile.mkdtemp(prefix='loudness-scan-', dir=args.work)
        self.prefs = os.path.join(self.work, 'prefs')
        self.sandbox = os.path.join(self.work, 'table')
        self.log = os.path.join(self.prefs, 'vpinball.log')
        self.env = dict(os.environ)
        if not args.sound:
            # SDL plays into nothing: the levels are measured before the output, so they are the same
            self.env['SDL_AUDIO_DRIVER'] = self.env['SDL_AUDIODRIVER'] = 'dummy'
        self.settings = self._settings()

    def _settings(self):
        """A copy of your settings, with Loudness on. Returns the text of your own file."""
        source = os.path.join(self.args.prefs, 'VPinballX.ini')
        self.shared_user = None
        if not os.path.isfile(source):
            # Settings kept next to the program: VPX then keeps one user folder for all the tables, next to it too
            source = os.path.join(app_folder(self.vpx), 'VPinballX.ini')
            self.shared_user = os.path.join(app_folder(self.vpx), 'user')
        if not os.path.isfile(source):
            sys.exit('No VPinballX.ini in %s nor next to VPX: start VPX once, or give --prefs FOLDER.' % self.args.prefs)
        with open(source, encoding='utf-8', errors='surrogateescape', newline='') as f:
            mine = f.read()
        text = set_ini(mine.replace('\r\n', '\n'), 'Player', 'Loudness', '1')
        if not self.args.dof:
            text = set_ini(text, 'Plugin.DOF', 'Enable', '0')
        os.makedirs(self.prefs)
        with open(os.path.join(self.prefs, 'VPinballX.ini'), 'w', encoding='utf-8', errors='surrogateescape', newline='') as f:
            f.write(text)
        return mine

    def target_of(self, table):
        """Where your VPX reads the measurements of TABLE."""
        folder = self.shared_user or os.path.join(os.path.dirname(table), 'user')
        return os.path.join(folder, os.path.splitext(os.path.basename(table))[0] + '.loudness.ini')

    def run_vpx(self, option, table, limit):
        """Runs VPX on the table of the work folder. Returns how it ended: 'closed', 'stuck', 'script' or 'stopped'."""
        with open(os.path.join(self.work, 'vpx-output.txt'), 'wb') as out:
            self.child = subprocess.Popen([self.vpx, '-PrefPath', self.prefs, option, table], cwd=os.path.dirname(self.vpx),
                                          env=self.env, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT)
            end = time.time() + limit
            how = 'closed'
            while self.child.poll() is None:
                time.sleep(1)
                if self.stopped:
                    how = 'stopped'
                elif time.time() > end:
                    how = 'stuck'
                elif self._log_has('Compile error'):
                    how = 'script'  # A script that does not compile never ends the game
                else:
                    continue
                self.child.terminate()
                try:
                    self.child.wait(10)
                except subprocess.TimeoutExpired:
                    self.child.kill()
                    self.child.wait()
            self.child = None
            return how

    def _log_has(self, text):
        try:
            with open(self.log, encoding='utf-8', errors='replace') as f:
                return text in f.read()
        except OSError:
            return False

    def measure(self, table):
        """Plays TABLE in the work folder and puts its measurements in place. Returns what was measured."""
        remove_tree(self.sandbox)
        if os.path.exists(self.log):
            os.unlink(self.log)
        mirror_table(table, self.sandbox)
        name = os.path.basename(table)
        copy = os.path.join(self.sandbox, name)
        script_file = os.path.splitext(copy)[0] + '.vbs'
        if not os.path.isfile(script_file):
            how = self.run_vpx('-ExtractVBS', copy, GRACE)
            if how == 'stopped':
                raise KeyboardInterrupt
            if not os.path.isfile(script_file):
                raise Skip('VPX could not read its script')
        with open(script_file, encoding='latin-1', newline='') as f:
            script = f.read()
        played = add_player(script, self.args.seconds)
        with open(script_file, 'w', encoding='latin-1', newline='') as f:
            f.write(played)
        self._shared_pinmame(rom_of(script))
        how = self.run_vpx('-Play', copy, self.args.seconds + GRACE)
        if how == 'stopped':
            raise KeyboardInterrupt
        if how == 'script':
            raise Skip('its script does not run with the player added')
        measured = os.path.join(self.sandbox, 'user', os.path.splitext(name)[0] + '.loudness.ini')
        sources = read_measurements(measured)
        if not sources:
            raise Skip('VPX did not close by itself, and nothing was measured' if how == 'stuck' else 'no sound was measured: no ball was played')
        notes = []
        try:
            level = float(get_ini(self.settings.replace('\r\n', '\n'), 'Player', 'LoudnessTarget') or DEFAULT_TARGET)
        except ValueError:
            level = DEFAULT_TARGET
        left = [k for k, v in sources.items() if k in CLIP_SOURCES and v < level]
        if left:
            notes.append('%s left to be learned while you play: too little of it was heard to turn it up' % ', '.join(left))
            sources = {k: v for k, v in sources.items() if k not in left}
            if not sources:
                raise Skip('only %s was heard, and too little of it' % ', '.join(left))
        target = self.target_of(table)
        os.makedirs(os.path.dirname(target), exist_ok=True)
        write_without(measured, target + '.part', left)
        os.replace(target + '.part', target)
        if rom_of(script) and 'PinMAME' not in sources:
            notes.append('the ROM %s was not heard' % rom_of(script))
        if how == 'stuck':
            notes.append('VPX did not close by itself')
        return sources, notes

    def keep_log(self, table, folder):
        """Keeps the VPX log of a game that went wrong, to find out why."""
        if os.path.isfile(self.log):
            os.makedirs(folder, exist_ok=True)
            shutil.copyfile(self.log, os.path.join(folder, os.path.splitext(os.path.basename(table))[0] + '.log'))

    def _shared_pinmame(self, rom):
        """A table without a pinmame folder of its own uses the one shared by all the tables: PinMAME looks next to the
        table first, so a mirror of the shared folder there keeps the played game out of your nvram."""
        if rom is None or any(os.path.isdir(os.path.join(self.sandbox, n, 'roms')) for n in os.listdir(self.sandbox) if n.lower() == 'pinmame'):
            return
        shared = self.args.pinmame or get_ini(self.settings, 'Plugin.PinMAME', 'PinMAMEPath') or os.path.expanduser('~/.pinmame')
        if os.path.isdir(os.path.join(shared, 'roms')):
            mirror_pinmame(shared, os.path.join(self.sandbox, 'pinmame'), rom)

    def close(self):
        remove_tree(self.work)


def read_measurements(path):
    """The sources VPX measured and their loudness, from a .loudness.ini file."""
    sources, section = {}, None
    try:
        with open(path, encoding='utf-8', errors='replace') as f:
            for line in f:
                line = line.strip()
                if line.startswith('['):
                    section = line[1:-1]
                elif section and section != 'Loudness' and line.startswith('Loudness'):
                    try:
                        sources[section] = float(line.split('=', 1)[1])
                    except ValueError:
                        pass
    except OSError:
        pass
    return sources


def write_without(source, target, sections):
    """Copies a .loudness.ini file without the given sources."""
    with open(source, encoding='utf-8', errors='surrogateescape', newline='') as f:
        lines = f.readlines()
    keep, out = True, []
    for line in lines:
        if line.startswith('['):
            keep = line.strip()[1:-1] not in sections
        if keep:
            out.append(line)
    with open(target, 'w', encoding='utf-8', errors='surrogateescape', newline='') as f:
        f.writelines(out)


def failed_before(report):
    """The tables the report says could not be measured, and that were not measured since."""
    failed = set()
    try:
        with open(report, encoding='utf-8') as f:
            for line in f:
                cells = line.rstrip('\n').split('\t')
                if len(cells) >= 3:
                    (failed.add if cells[1] == 'not measured' else failed.discard)(cells[2])
    except OSError:
        pass
    return failed


def find_tables(root):
    tables = []
    for folder, dirs, files in os.walk(root):
        dirs[:] = sorted(d for d in dirs if d.lower() not in SKIPPED | WRITTEN | SORTED and not d.startswith('.'))
        tables += [os.path.join(folder, f) for f in sorted(files) if f.lower().endswith('.vpx') and not f.startswith('.')]
    return tables


def main():
    p = argparse.ArgumentParser(description='Measures every table of a folder for Loudness, without anyone playing.',
                                epilog='A table that already has its measurements is skipped: stop the scan with Ctrl+C, start it again and it goes on.')
    p.add_argument('tables', help='the folder that holds your tables (its subfolders are searched too)')
    p.add_argument('--vpx', default=find_vpx(), help='the Visual Pinball X program, with Loudness (default: %(default)s)')
    p.add_argument('--prefs', default=default_prefs(), help='the folder of your VPinballX.ini (default: %(default)s)')
    p.add_argument('--pinmame', help='the PinMAME folder shared by your tables, if they have none of their own (default: the one of your settings, else ~/.pinmame)')
    p.add_argument('--seconds', type=int, default=120, help='length of the game played on each table (default: %(default)s)')
    p.add_argument('--only', action='append', default=[], metavar='TEXT', help='only the tables whose name contains TEXT (may be given several times)')
    p.add_argument('--redo', action='store_true', help='measure again the tables that already have their measurements')
    p.add_argument('--retry', action='store_true', help='try again the tables the report says could not be measured')
    p.add_argument('--limit', type=int, metavar='N', help='stop after N tables')
    p.add_argument('--until', metavar='HH:MM', help='start no table after this time')
    p.add_argument('--sound', action='store_true', help='let the games be heard (by default the sound goes nowhere)')
    p.add_argument('--dof', action='store_true', help='leave DOF as it is in your settings (by default it is off: no solenoid, no light)')
    p.add_argument('--work', metavar='FOLDER', help='where the work folder is made (default: the temporary folder of the system); on the disk of the tables, no table is copied')
    p.add_argument('--report', default='loudness-scan.tsv', metavar='FILE', help='one line per table is added to this file (default: %(default)s)')
    p.add_argument('--list', action='store_true', help='only list what would be measured')
    args = p.parse_args()

    if not os.path.isdir(args.tables):
        sys.exit('Not a folder: ' + args.tables)
    if not args.vpx or not os.path.isfile(args.vpx):
        sys.exit('Visual Pinball X was not found: give it with --vpx PROGRAM.')
    end = None
    if args.until:
        hour, minute = (int(x) for x in args.until.split(':'))
        end = datetime.datetime.now().replace(hour=hour, minute=minute, second=0, microsecond=0)
        if end <= datetime.datetime.now():
            end += datetime.timedelta(days=1)

    scan = Scan(args)
    try:
        tables = [t for t in find_tables(args.tables) if not args.only or any(o.lower() in os.path.basename(t).lower() for o in args.only)]
        failed = set() if args.retry else failed_before(args.report)
        todo = [t for t in tables if (args.redo or not os.path.isfile(scan.target_of(t))) and os.path.relpath(t, args.tables) not in failed]
        given_up = sum(1 for t in tables if os.path.relpath(t, args.tables) in failed)
        print('%d tables in %s: %d to measure, %d already have their measurements%s' % (len(tables), args.tables, len(todo), len(tables) - len(todo) - given_up,
              ', %d could not be measured before (--retry tries them again)' % given_up if given_up else ''))
        if args.limit is not None:
            todo = todo[:args.limit]
        if args.list:
            for t in todo:
                print(os.path.relpath(t, args.tables))
            return 0
        if vpx_running():
            print('A Visual Pinball X is running: somebody may be playing. Nothing was started.')
            return 3

        def stop(*_):
            scan.stopped = True
        signal.signal(signal.SIGINT, stop)
        signal.signal(signal.SIGTERM, stop)

        counts = {'measured': 0, 'not measured': 0}
        logs = os.path.splitext(os.path.abspath(args.report))[0] + '-logs'
        for n, table in enumerate(todo, 1):
            if scan.stopped:
                break
            if end and datetime.datetime.now() >= end:
                print('It is past %s: no other table is started.' % args.until)
                break
            if n > 1 and vpx_running():
                print('A Visual Pinball X was started: somebody is playing. The scan stops here; start it again to go on.')
                break
            name = os.path.splitext(os.path.basename(table))[0]
            print('[%d/%d] %s ...' % (n, len(todo), name), end=' ', flush=True)
            began = time.time()
            try:
                sources, notes = scan.measure(table)
                result, detail = 'measured', ', '.join('%s %.1f LUFS' % (k, v) for k, v in sorted(sources.items()))
                if notes:
                    detail += ' (%s)' % '; '.join(notes)
                    scan.keep_log(table, logs)
            except Skip as e:
                result, detail = 'not measured', str(e)
                scan.keep_log(table, logs)
            except KeyboardInterrupt:
                print('stopped')
                break
            except OSError as e:
                result, detail = 'not measured', 'file error: %s' % e
            counts[result] += 1
            print('%s%s (%d s)' % ('' if result == 'measured' else 'NOT MEASURED: ', detail, time.time() - began))
            with open(args.report, 'a', encoding='utf-8') as f:
                f.write('%s\t%s\t%s\t%s\n' % (datetime.datetime.now().strftime('%Y-%m-%d %H:%M'), result, os.path.relpath(table, args.tables), detail))
        print('%d measured, %d not measured. Details: %s' % (counts['measured'], counts['not measured'], os.path.abspath(args.report)))
        return 0
    finally:
        scan.close()


if __name__ == '__main__':
    sys.exit(main())
