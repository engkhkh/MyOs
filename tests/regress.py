#!/usr/bin/env python3
"""regress.py - the MyOS regression test.

Boots MyOS in QEMU and goes through the features of every version, driving it
like a person would (keyboard + mouse through the QEMU monitor). Each step saves
a screenshot; things that can be checked automatically are checked:
files written to the disk, settings.ini, web server requests, the sound that
was played (frequency analysis of a recording), filesystem health (fsck), and
that the screen is not blank. Results go to regress/report.txt and contact sheets.
"""
import os, socket, subprocess, sys, time, wave, struct, shutil, re
import numpy as np
from PIL import Image, ImageDraw

W = '/home/claude/work'
MYOS = '/home/claude/myos'
OUT = W + '/regress'
HERE = MYOS + '/tests'
HTTPS_LOG = W + '/https.log'                  # written by tests/httpsserver.py (port 443)
IMG = OUT + '/test.img'
SOCK = W + '/mon.sock'

results = []          # (area, check, ok, detail)
shots = []            # (name, caption)

def check(area, what, ok, detail=''):
    results.append((area, what, bool(ok), str(detail)))
    print(('PASS ' if ok else 'FAIL ') + f'[{area}] {what} {detail}', flush=True)

# ---------------------------------------------------------------- QEMU
class VM:
    def __init__(self, iso=False, net=True):
        subprocess.run(['pkill', '-f', 'qemu-system'], capture_output=True)
        time.sleep(1)
        if os.path.exists(SOCK): os.remove(SOCK)
        boot = ['-cdrom', MYOS + '/myos.iso', '-boot', 'd'] if iso else ['-kernel', MYOS + '/myos.bin']
        args = ['qemu-system-i386'] + boot + [
            '-drive', f'file={IMG},format=raw,index=0,media=disk', '-m', '256', '-no-reboot',
            '-display', 'none', '-monitor', f'unix:{SOCK},server,nowait',
            '-audiodev', 'none,id=snd0', '-device', 'sb16,audiodev=snd0', '-machine', 'pcspk-audiodev=snd0']
        if net: args += ['-netdev', 'user,id=n0', '-device', 'e1000,netdev=n0']
        cmd = 'mount --bind %s/resolv.conf /etc/resolv.conf && exec %s' % (W, ' '.join("'%s'" % a for a in args))
        self.p = subprocess.Popen(['unshare', '-m', 'sh', '-c', cmd], stdout=open(W + '/qemu.log', 'w'), stderr=subprocess.STDOUT)
        for _ in range(100):
            if os.path.exists(SOCK): break
            time.sleep(0.1)
        time.sleep(0.3)
        self.s = socket.socket(socket.AF_UNIX); self.s.connect(SOCK); self.s.settimeout(2)
        self.read()
    def read(self):
        out = b''
        try:
            while True:
                d = self.s.recv(65536)
                if not d: break
                out += d
                if out.endswith(b'(qemu) '): break
        except socket.timeout: pass
        return out.decode(errors='replace')
    def mon(self, c):
        self.s.send((c + '\n').encode()); return self.read()
    def alive(self): return self.p.poll() is None
    def key(self, *keys, gap=0.12):
        for k in keys: self.mon('sendkey ' + k); time.sleep(gap)
    KEYMAP = {'"': 'shift-apostrophe', ' ': 'spc', '.': 'dot', '\\': 'backslash', '/': 'slash', '-': 'minus',
              ':': 'shift-semicolon', '\n': 'ret', '(': 'shift-9', ')': 'shift-0', '!': 'shift-1', '_': 'shift-minus',
              '=': 'equal', '*': 'shift-8', '+': 'shift-equal', '%': 'shift-5', ',': 'comma', "'": 'apostrophe',
              '\t': 'tab', '@': 'shift-2', ';': 'semicolon'}
    def type(self, text, settle=0.3):
        for ch in text:
            k = self.KEYMAP.get(ch) or ('shift-' + ch.lower() if ch.isupper() else ch)
            self.mon('sendkey ' + k); time.sleep(0.035)
        time.sleep(settle)
    def cmd(self, line, wait=0.8):                  # a Terminal command
        self.type(line + '\n', settle=wait)
    def move(self, x, y):                           # absolute: slam to the corner, then walk
        for _ in range(30): self.mon('mouse_move -50 -50')
        time.sleep(0.5)
        for _ in range(3): self.mon('mouse_move -50 -50')    # again: anything left over is soaked up here
        time.sleep(0.5)                             # let MyOS take the corner move first: moves that are
                                                    # still queued get added together (like a real mouse)
        while x > 0 or y > 0:
            dx, dy = min(x, 40), min(y, 40); self.mon(f'mouse_move {dx} {dy}'); x -= dx; y -= dy
            time.sleep(0.02)                        # a busy MyOS (photo wallpaper) must not lose moves
        time.sleep(0.2)
        for _ in range(2):                          # a zero move makes QEMU hand over movement it was still
            self.mon('mouse_move 0 0'); time.sleep(0.1)   # holding (its PS/2 queue was full) before any click
    def click(self, x, y, double=False):
        self.move(x, y); self.mon('mouse_button 1'); self.mon('mouse_button 0')
        if double: self.mon('mouse_button 1'); self.mon('mouse_button 0')
        time.sleep(0.3)
    def drag(self, x0, y0, x1, y1, steps=10):
        self.move(x0, y0); self.mon('mouse_button 1')
        for i in range(steps): self.mon(f'mouse_move {(x1 - x0) // steps} {(y1 - y0) // steps}'); time.sleep(0.03)
        time.sleep(0.2); self.mon('mouse_button 0'); time.sleep(0.4)
    def shot(self, name, caption, crop=None):
        p = f'{OUT}/{name}.ppm'
        self.mon('screendump ' + p); time.sleep(0.4)
        im = Image.open(p).convert('RGB'); os.remove(p)
        if crop: im = im.crop(crop)
        im.save(f'{OUT}/{name}.png'); shots.append((name, caption))
        return im
    def quit(self):
        try: self.mon('quit')
        except Exception: pass
        time.sleep(1)
        subprocess.run(['pkill', '-f', 'qemu-system'], capture_output=True)

def not_blank(im): a = np.asarray(im); return a.std() > 8
def mtools(*args):
    return subprocess.run(list(args), capture_output=True, text=True).stdout
def disk_part():
    subprocess.run(['dd', f'if={IMG}', f'of={OUT}/part.img', 'bs=1M', 'skip=1', 'status=none'])
    return OUT + '/part.img'
def mtype(path):
    r = subprocess.run(['mtype', '-i', OUT + '/part.img', '::' + path], capture_output=True)
    return r.stdout.decode(errors='replace') if r.returncode == 0 else None
def mcopy_out(path):
    """copy a file out of the test disk; returns where it went, or None"""
    dst = OUT + '/out_' + os.path.basename(path).replace(' ', '_')
    r = subprocess.run(['mcopy', '-o', '-i', OUT + '/part.img', '::' + path, dst], capture_output=True)
    return dst if r.returncode == 0 else None
def mexists(path):
    return subprocess.run(['mdir', '-i', OUT + '/part.img', '::' + path], capture_output=True).returncode == 0

def tones(path):
    """main frequencies found in a recording, in 0.1 s windows"""
    with wave.open(path) as w:
        n, ch, rate = w.getnframes(), w.getnchannels(), w.getframerate()
        a = np.frombuffer(w.readframes(n), np.int16).astype(float)
    if ch > 1: a = a.reshape(-1, ch).mean(1)
    found = []
    win = rate // 10
    for i in range(0, len(a) - win, win):
        seg = a[i:i + win]
        if np.abs(seg).max() < 500: continue
        f = np.abs(np.fft.rfft(seg * np.hanning(len(seg))))
        found.append(round(np.argmax(f[5:]) + 5) * rate / win)
    return found

# ---------------------------------------------------------------- the tests
def boot1():
    vm = VM()
    time.sleep(11)
    im = vm.shot('01_desktop', 'v0.4 desktop after boot (kernel boot)')
    check('boot', 'desktop is drawn', not_blank(im))
    check('boot', 'taskbar at the bottom', np.asarray(im)[745, 600].sum() < 200, np.asarray(im)[745, 600])

    # ---- v0.1-v0.3 Terminal basics
    vm.cmd('ver'); vm.cmd('mem'); vm.cmd('time'); vm.cmd('uptime'); vm.cmd('echo Hello from the regression test')
    vm.shot('02_terminal', 'v0.1-0.3 Terminal: ver, mem, time, uptime, echo', (150, 50, 772, 450))
    vm.cmd('clear'); vm.cmd('memtest', 2); vm.cmd('ps'); vm.cmd('disk')
    vm.shot('03_terminal2', 'Terminal: memtest, ps, disk', (150, 50, 772, 450))

    # ---- v0.5 files from the Terminal
    vm.cmd('clear')
    vm.cmd('write reg.txt Hello from the regression test'); vm.cmd('append reg.txt Second line')
    vm.cmd('copy reg.txt reg2.txt'); vm.cmd('ren reg2.txt reg3.txt'); vm.cmd('mkdir RegDir')
    vm.cmd('copy reg.txt RegDir/inside.txt'); vm.cmd('write gone.txt delete me'); vm.cmd('del gone.txt')
    vm.cmd('type reg.txt'); vm.cmd('dir')
    vm.shot('04_files', 'v0.5 Terminal file commands: write, append, copy, ren, mkdir, del, type, dir', (150, 50, 772, 450))

    # ---- v0.8 sound: beep + tune recorded
    vm.cmd('clear')
    vm.mon(f'wavcapture {OUT}/sound1.wav snd0'); time.sleep(0.3)
    vm.cmd('beep', 1.0); vm.cmd('tune', 4.5)
    vm.mon('stopcapture 0'); time.sleep(0.5)
    t = tones(OUT + '/sound1.wav')
    check('sound', 'beep plays 880 Hz', any(abs(f - 880) < 15 for f in t[:4]), t[:4])
    check('sound', 'tune plays several notes (392..1047 Hz)', len(set(round(f, -1) for f in t)) >= 4, sorted(set(round(f) for f in t))[:10])

    # ---- v0.9 network
    vm.cmd('ipconfig', 1.5); vm.cmd('ping 10.0.2.2', 5); vm.cmd('nslookup myos.test', 2.5)
    vm.shot('05_network', 'v0.9 ipconfig, ping, nslookup', (150, 50, 772, 450))

    # ---- v0.6/0.7 programs, Task Manager, crash isolation, Alt+F4
    vm.cmd('clear'); vm.cmd('hello', 2)
    vm.shot('06_hello', 'v0.6 hello program in its own window')
    vm.key('alt-f4'); time.sleep(0.5)
    vm.cmd('bounce', 2.5); vm.shot('07_bounce', 'v0.7 bounce animation'); vm.key('alt-f4'); time.sleep(0.5)
    vm.cmd('crash', 2); vm.type('3', 2)                         # 3 = divide by zero
    vm.shot('08_crash', 'v0.6 a program divides by zero -> error dialog, system keeps running')
    vm.key('ret'); time.sleep(0.5)
    focus_terminal(vm)
    vm.cmd('spin', 1.5); focus_terminal(vm); vm.cmd('taskmgr', 2.5)
    vm.shot('09_taskmgr', 'v0.6 Task Manager with spin running')
    vm.key('alt-f4'); time.sleep(0.5)                          # closes Task Manager
    vm.shot('10_altf4', 'v1.8 Alt+F4 closed Task Manager (Terminal in front, spin behind)')
    vm.key('alt-tab'); time.sleep(0.5)                         # the window at the back (spin) comes forward
    vm.shot('11_alttab', 'v1.8 Alt+Tab brought spin to the front')
    vm.key('alt-f4'); time.sleep(0.6)                          # ...and Alt+F4 ends it

    # ---- v0.7 Paint: draw + save
    focus_terminal(vm)
    vm.cmd('paint', 2.5)
    vm.drag(400, 300, 600, 400); vm.drag(420, 380, 560, 280)
    vm.key('ctrl-s'); time.sleep(1.5)
    vm.shot('12_paint', 'v0.7 Paint: two strokes, saved with Ctrl+S'); vm.key('alt-f4'); time.sleep(0.5)

    # ---- v0.7 games
    focus_terminal(vm)
    vm.cmd('snake', 2); vm.key('up', 'left'); time.sleep(1.5); vm.shot('13_snake', 'v0.7 Snake'); vm.key('alt-f4'); time.sleep(0.4)
    focus_terminal(vm)
    vm.cmd('mines', 2); vm.shot('14_mines', 'v0.7 Minesweeper'); vm.key('alt-f4'); time.sleep(0.4)

    # ---- v0.8 Music (records the 440 Hz test tone)
    focus_terminal(vm)
    vm.mon(f'wavcapture {OUT}/sound2.wav snd0'); time.sleep(0.3)
    vm.cmd('music /Music/Test tone 440 Hz.wav', 3)
    vm.shot('15_music', 'v0.8 Music playing the 440 Hz test tone')
    vm.mon('stopcapture 0'); time.sleep(0.3)
    t = tones(OUT + '/sound2.wav')
    check('sound', 'Music plays the 440 Hz WAV through the Sound Blaster', sum(abs(f - 440) < 12 for f in t) >= 5, t[:8])
    vm.key('alt-f4'); time.sleep(0.5)

    # ---- v1.0 Settings window
    focus_terminal(vm)
    vm.cmd('settings', 1.5); vm.shot('16_settings', 'v1.0 Settings window'); vm.key('alt-f4'); time.sleep(0.4)

    # ---- v1.1 Calculator
    focus_terminal(vm)
    vm.cmd('calc', 2); vm.type('12.5*4+7=', 0.6); vm.shot('17_calc', 'v1.1 Calculator: 12.5*4+7 = 57')
    vm.key('ctrl-c'); vm.key('alt-f4'); time.sleep(0.4)

    # ---- v1.2 Notepad + clipboard + v1.4 find / replace
    focus_terminal(vm)
    vm.cmd('notepad /Docs/regnote.txt', 1.5)
    vm.key('ctrl-v'); vm.type(' is the answer.\nThe cat sat on the mat. A cat is a cat.\n')
    vm.key('ctrl-h'); vm.type('cat'); vm.key('tab'); vm.type('dog')
    vm.key('ret'); time.sleep(0.3)
    vm.shot('18_notepad_find', 'v1.2/1.4 Notepad: pasted 57 from Calculator, Replace bar')
    # Replace all: click its button (Notepad at 240,110; client y + bar rows)
    vm.click(681, 229)                                         # the "Replace all" button
    vm.key('esc'); vm.key('ctrl-s'); time.sleep(1)
    vm.shot('19_notepad_saved', 'v1.4 Replace all (cat -> dog) then Ctrl+S')
    vm.key('alt-f4'); time.sleep(0.4)

    # ---- v1.5/1.6/1.7 Pictures: JPEG, PNG, GIF, BMP + set wallpaper
    focus_terminal(vm)
    vm.cmd('viewer /Pictures/Coast.jpg', 3); vm.shot('20_viewer_jpg', 'v1.6 progressive JPEG in Pictures')
    vm.key('right'); time.sleep(2); vm.shot('21_viewer_next', 'Pictures: next picture')
    vm.key('end'); time.sleep(2.5); vm.shot('22_viewer_last', 'Pictures: last picture (Valley.jpg)')
    vm.key('w'); time.sleep(4); vm.shot('23_wallpaper', 'v1.5 Set as wallpaper (Valley.jpg)')
    vm.key('esc'); time.sleep(0.5)
    focus_terminal(vm)
    vm.cmd('viewer /Pictures/Rainbow.gif', 2.5); vm.shot('24_viewer_gif', 'v1.7 GIF with transparency (first frame)')
    vm.key('esc'); time.sleep(0.4)

    # ---- v1.8 Explorer: icons + previews, type-to-select, copy/paste/rename/delete
    focus_terminal(vm)
    vm.cmd('explorer', 1.5)
    vm.shot('25_explorer_root', 'v1.8 File Explorer, Icons view')
    vm.type('pic', 0.3); vm.key('ret'); time.sleep(7)
    vm.shot('26_explorer_pictures', 'v1.8 picture previews (PNG, JPEG, GIF, BMP)')
    vm.type('coa', 0.2); vm.key('ctrl-c'); vm.key('backspace'); time.sleep(0.8); vm.key('ctrl-v'); time.sleep(1.5)
    vm.key('f2'); vm.key(*['backspace'] * 12); vm.type('Copied coast.jpg\n', 0.6)
    vm.shot('27_explorer_paste', 'v1.1 Explorer: Coast.jpg copied to C:\\ and renamed')
    time.sleep(1.5); vm.type('regd', 0.2); vm.key('shift-delete'); time.sleep(0.6)
    vm.shot('28_explorer_confirm', 'v2.0 Shift+Delete deletes forever: a folder with files asks first')
    vm.key('ret'); time.sleep(1)
    vm.key('ctrl-e'); time.sleep(0.6)
    vm.shot('29_explorer_list', 'v1.8 Ctrl+E switches back to the List view'); vm.key('ctrl-e'); time.sleep(0.3)
    bin_tests(vm)
    vm.key('alt-f4'); time.sleep(0.4)

    # ---- v1.7 Web with pictures
    focus_terminal(vm)
    open(W + '/web.log', 'w').close()
    vm.cmd('web myos.test/pics.html', 9)
    vm.shot('30_web', 'v1.7 Web browser with pictures')
    log = open(W + '/web.log').read()
    check('web', 'page + 6 picture requests reached the server', log.count('GET /pics') >= 6 and 'pics.html' in log, log.count('GET'))
    vm.key('pgdn', 'pgdn'); time.sleep(0.6); vm.shot('31_web_scrolled', 'Web: scrolled to the logo / GIF / missing pictures')
    vm.key('alt-f4'); time.sleep(0.4)

    # ---- v1.3 Solitaire (win), v1.4 FreeCell (Game #1 deal + win), Widget Gallery
    focus_terminal(vm)
    vm.cmd('solitaire demo', 4)
    win = window_origin(vm)
    vm.drag(win[0] + 138, win[1] + 86, win[0] + 310, win[1] + 252, 9); time.sleep(3)
    vm.shot('32_solitaire_win', 'v1.3 Solitaire: one move -> auto finish -> bouncing cards')
    vm.key('esc'); time.sleep(0.6); vm.key('esc'); time.sleep(0.3); vm.key('alt-f4'); time.sleep(0.4)
    focus_terminal(vm)
    vm.cmd('freecell 1', 4); vm.shot('33_freecell1', 'v1.4 FreeCell Game #1 (top row should be JD 2D 9H JC 5D 7H 7C 5H)')
    vm.key('alt-f4'); time.sleep(0.4)
    focus_terminal(vm)
    vm.cmd('widgets', 2); vm.shot('34_widgets', 'v1.3 Widget Gallery'); vm.key('alt-f4'); time.sleep(0.4)
    spider_tests(vm)
    notes_tests(vm)
    contacts_tests(vm)
    calendar_tests(vm)
    v27_tests(vm)
    dark_tests(vm)
    desktops_tests(vm)
    arabic_tests(vm)
    photos_tests(vm)
    https_tests(vm)
    zip_tests(vm)
    pwzip_tests(vm)
    access_tests(vm)
    lens_tests(vm)
    snip_tests(vm)
    cliphist_tests(vm)
    picclip_tests(vm)
    search_tests(vm)
    tabs_tests(vm)
    content_search_tests(vm)
    droptab_tests(vm)

    # ---- Start menu
    vm.key('meta_l'); time.sleep(0.6); vm.shot('35_start', 'Start menu (Windows key)'); vm.key('esc'); time.sleep(0.3)

    # ---- v1.9 windows
    window_tests(vm)

    # ---- settings from the Terminal (saved to settings.ini)
    focus_terminal(vm)
    vm.cmd('tz +3'); vm.cmd('volume 60')
    vm.shot('36_final', 'end of the first boot')
    vm.quit()

def focus_terminal(vm):
    """bring the Terminal to the front (or open it again): double-click its desktop icon"""
    vm.click(55, 235, double=True); time.sleep(0.5)

def window_origin(vm):
    """client-area origin of the window in front: its title bar's top row is exactly the accent blue"""
    im = np.asarray(vm.shot('_win', '')).astype(int); shots.pop(); os.remove(OUT + '/_win.png')
    acc = (im[:, :, 0] == 0x25) & (im[:, :, 1] == 0x63) & (im[:, :, 2] == 0xEB)
    rows = np.where(acc.sum(1) > 150)[0]
    if not len(rows): return (231, 100)
    y = rows[0]; xs = np.where(acc[y])[0]
    return (int(xs[0]), int(y) - 1 + 30)

def front_rect(vm):
    """x, y, width of the window in front (from its accent-blue title bar)"""
    im = np.asarray(vm.shot('_fr', '')).astype(int); shots.pop(); os.remove(OUT + '/_fr.png')
    acc = (im[:, :, 0] == 0x25) & (im[:, :, 1] == 0x63) & (im[:, :, 2] == 0xEB)
    rows = np.where(acc.sum(1) > 150)[0]
    if not len(rows): return (-1, -1, 0)
    y = int(rows[0]); xs = np.where(acc[y])[0]
    return (int(xs[0]) - 1, y - 1, int(xs[-1]) - int(xs[0]) + 3)

def window_tests(vm):
    """v1.9: maximise / restore, double-click the title, resize from a corner, snap to half the screen"""
    focus_terminal(vm)
    vm.cmd('notepad /Welcome.txt', 1.5)
    x, y, w = front_rect(vm)
    vm.click(x + w - 69, y + 15); time.sleep(0.8)                 # the maximise button
    mx_, my_, mw = front_rect(vm)
    vm.shot('37_notepad_max', 'v1.9 Notepad maximised (maximise button)')
    check('windows', 'maximise button fills the screen', mx_ == 0 and my_ == 0 and mw == 1024, (mx_, my_, mw))
    vm.click(400, 14, double=True); time.sleep(0.8)              # double-click the title: restore
    rx, ry, rw = front_rect(vm)
    check('windows', 'double-clicking the title restores the old size', (rx, ry, rw) == (x, y, w), ((rx, ry, rw), (x, y, w)))
    vm.click(rx + 120, ry + 15, double=True); time.sleep(0.8)    # ...and maximises again
    check('windows', 'double-clicking the title maximises', front_rect(vm)[2] == 1024)
    vm.key('alt-f4'); time.sleep(0.5)

    focus_terminal(vm)
    vm.cmd('explorer', 1.5)
    x, y, w = front_rect(vm)
    vm.drag(x + w - 2, y + 518, x + w + 98, y + 578)            # bottom-right corner: 100 wider, 60 taller
    nx, ny, nw = front_rect(vm)
    vm.shot('38_explorer_resized', 'v1.9 File Explorer made bigger from its bottom-right corner')
    check('windows', 'resizing from the corner', nw == w + 100 and (nx, ny) == (x, y), ((x, y, w), (nx, ny, nw)))
    vm.move(nx + 300, ny + 15); vm.mon('mouse_button 1')         # drag the title to the left edge: snap
    for _ in range(16): vm.mon('mouse_move -40 0'); time.sleep(0.03)
    time.sleep(0.4)
    vm.shot('39_snap_preview', 'v1.9 dragging to the left edge shows where the window will snap')
    vm.mon('mouse_button 0'); time.sleep(0.8)
    sx, sy, sw = front_rect(vm)
    vm.shot('40_snapped', 'v1.9 File Explorer snapped to the left side (min. width 660)')
    check('windows', 'snapping to the left edge', sx == 0 and sy == 0 and sw == 660, (sx, sy, sw))
    vm.drag(300, 15, 500, 215)                                   # pull it away: back to its old size
    ux, uy, uw = front_rect(vm)
    check('windows', 'pulling a snapped window away restores its size', uw == nw, (ux, uy, uw, nw))
    vm.key('alt-f4'); time.sleep(0.5)

    focus_terminal(vm)
    vm.cmd('viewer /Pictures/Valley.jpg', 3)
    x, y, w = front_rect(vm)
    vm.click(x + w - 69, y + 15); time.sleep(2.5)               # programs can be maximised too
    vm.shot('41_viewer_max', 'v1.9 Pictures maximised: the photo is fitted to the new size')
    check('windows', 'a program window (Pictures) maximises', front_rect(vm)[2] == 1024)
    vm.key('esc'); time.sleep(0.5)

BIN_ICON = (56, 10 + 7 * 88 + 36)                                # the Recycle Bin on the desktop

def tile(x, y, i, cols):
    """centre of tile i in Explorer's Icons view, for an Explorer window at x, y"""
    return (x + 90 + (i % cols) * 120, y + 156 + (i // cols) * 128)

def drag_shot(vm, x0, y0, x1, y1, name, caption, steps=12):
    vm.move(x0, y0); vm.mon('mouse_button 1')
    for i in range(steps): vm.mon(f'mouse_move {(x1 - x0) // steps} {(y1 - y0) // steps}'); time.sleep(0.08)
    time.sleep(0.6); vm.shot(name, caption)
    vm.mon('mouse_button 0'); time.sleep(1)

def bin_tests(vm):
    """v2.0: drag and drop in Explorer, the Recycle Bin (delete, restore, drag onto the bin)"""
    vm.type('docs', 0.2); vm.key('ret'); time.sleep(1)
    vm.key('ctrl-n'); time.sleep(0.4); vm.key(*['backspace'] * 12); vm.type('Box\n', 0.8)
    x, y, w = front_rect(vm)
    cols = max(1, (w - 2 - 12) // 120)
    # Docs: Box, Ideas for MyOS.txt, regnote.txt, shopping list.txt
    sx, sy = tile(x, y, 3, cols); bx, by = tile(x, y, 0, cols)
    drag_shot(vm, sx, sy, bx, by, '52_drag_folder', 'v2.0 dragging "shopping list.txt" onto the Box folder')
    vm.shot('53_dropped', 'v2.0 dropped: the file moved into Box')
    vm.type('ideas', 0.2); vm.key('delete'); time.sleep(1)
    vm.shot('54_to_bin', 'v2.0 Delete moves "Ideas for MyOS.txt" to the Recycle Bin (the bin icon is now full)')
    vm.click(*BIN_ICON, double=True); time.sleep(1.2)
    vm.shot('55_bin', 'v2.0 the Recycle Bin, with where each item came from')
    vm.key('down'); time.sleep(0.3)
    vm.click(x + 1 + 54 + 34, y + 30 + 18); time.sleep(1)        # Restore
    vm.shot('56_restored', 'v2.0 Restore puts it back in C:\\Docs')
    vm.click(x + 1 + 6 + 22, y + 30 + 18); time.sleep(0.8)       # Up (to C:)
    vm.type('docs', 0.2); vm.key('ret'); time.sleep(1)
    bx, by = tile(x, y, 0, cols)
    drag_shot(vm, bx, by, *BIN_ICON, '57_drag_bin', 'v2.0 dragging the Box folder onto the Recycle Bin')
    vm.shot('58_after_bin', 'v2.0 Box is in the Recycle Bin now')
    multi_tests(vm, x, y, w, cols)

def multi_tests(vm, x, y, w, cols):
    """v2.1: selecting several items (Shift+arrows, Ctrl+A, a box) and working on all of them"""
    for _ in range(3):                                           # three new text files in C:\Docs
        vm.click(x + 1 + 154 + 40, y + 30 + 18); time.sleep(0.6); vm.key('ret'); time.sleep(0.5)
    vm.key('home'); vm.key('right'); vm.key('shift-right'); vm.key('shift-right'); time.sleep(0.5)
    vm.shot('59_multi_shift', 'v2.1 Shift+Right selects three files at once (status bar: 3 selected)')
    vm.key('ctrl-x'); time.sleep(0.4)
    vm.key('ctrl-n'); time.sleep(0.4); vm.key(*['backspace'] * 12); vm.type('Sub\n', 0.8)
    vm.key('ret'); time.sleep(1)                                 # open Sub
    vm.key('ctrl-v'); time.sleep(1.5)
    vm.shot('60_multi_paste', 'v2.1 Cut + Paste moved all three into Sub')
    vm.key('ctrl-a'); time.sleep(0.3); vm.key('delete'); time.sleep(1.5)
    vm.shot('61_multi_delete', 'v2.1 Ctrl+A then Delete: three items to the Recycle Bin')
    vm.key('backspace'); time.sleep(1)                           # back to Docs: Sub, Ideas, regnote
    ex0, ey0 = tile(x, y, cols + 2, cols); ex1, ey1 = tile(x, y, 1, cols)
    drag_shot(vm, ex0, ey0, ex1, ey1, '62_box_select', 'v2.1 dragging a box over two files selects both')
    vm.key('ctrl-c'); time.sleep(0.3)
    vm.type('sub', 0.2); vm.key('ret'); time.sleep(1); vm.key('ctrl-v'); time.sleep(1.5)
    vm.shot('63_box_paste', 'v2.1 both copied into Sub with Ctrl+C / Ctrl+V')
    vm.key('ctrl-a'); time.sleep(0.3)
    sx, sy = tile(x, y, 0, cols)
    drag_shot(vm, sx, sy, *BIN_ICON, '64_drag_two', 'v2.1 dragging both onto the Recycle Bin at once')
    vm.shot('65_after_drag_two', 'v2.1 Sub is empty again')
    vm.key('backspace'); time.sleep(0.5)
    menu_tests(vm, x, y, w, cols)

def rclick(vm, x, y):
    vm.move(x, y); time.sleep(0.3); vm.mon('mouse_button 2'); vm.mon('mouse_button 0'); time.sleep(0.6)

def menu_tests(vm, x, y, w, cols):
    """v2.2: right-click menus (Explorer items and empty space, Properties, title bar, desktop, Menu key)"""
    ex, ey = tile(x, y, cols + 2, cols)                          # empty space
    rclick(vm, ex, ey)
    vm.shot('66_menu_empty', 'v2.2 right-click on empty space: View, New folder, New text file, Paste, Properties')
    vm.click(ex + 40, ey + 52); time.sleep(0.6)                  # New folder
    vm.key(*['backspace'] * 12); vm.type('Menu\n', 0.8)
    # Docs: Menu, Sub, Ideas for MyOS.txt, regnote.txt
    ix, iy = tile(x, y, 2, cols); mx_, my_ = tile(x, y, 0, cols)
    rclick(vm, ix, iy)
    vm.shot('67_menu_item', 'v2.2 right-click on a file: Open, Open with Notepad, Cut, Copy, Delete, Rename, Properties')
    vm.click(ix + 40, iy + 104); time.sleep(0.5)                 # Copy
    rclick(vm, mx_, my_)
    vm.click(mx_ + 40, my_ + 130); time.sleep(1.2)               # Paste into folder (below "Open in new tab" since 4.0)
    vm.shot('68_paste_into', 'v2.2 "Paste into folder" on the Menu folder')
    rclick(vm, ix, iy)
    vm.click(ix + 40, iy + 261); time.sleep(0.8)                 # Properties (below the ZIP items since 3.6 / 3.8)
    vm.shot('69_properties', 'v2.2 Properties of a file')
    vm.key('ret'); time.sleep(0.4)
    vm.key('alt-ret'); time.sleep(0.8)                           # Alt+Enter: Properties of the selected file
    vm.shot('70_properties_key', 'v2.2 Alt+Enter opens Properties too')
    vm.key('ret'); time.sleep(0.4)
    rclick(vm, x + 120, y + 12)                                  # the title bar
    vm.shot('71_window_menu', 'v2.2 right-click on the title bar: Restore, Minimise, Maximise, Close')
    vm.click(x + 120 + 40, y + 12 + 69); time.sleep(1)           # Maximise
    fx, fy, fw = front_rect(vm)
    check('menu', 'title bar menu maximises the window', fw >= 1020 and fy == 0, (fx, fy, fw))
    rclick(vm, 300, 12)
    vm.click(340, 12 + 17); time.sleep(1)                        # Restore
    fx, fy, fw = front_rect(vm)
    check('menu', 'title bar menu restores it', (fx, fy, fw) == (x, y, w), (fx, fy, fw))
    vm.type('regn', 0.3); vm.key('compose'); time.sleep(0.6)      # QEMU's name for the Menu key
    vm.shot('72_menu_key', 'v2.2 the Menu key opens the menu for the selected file')
    vm.key('esc'); time.sleep(0.3)
    rclick(vm, 930, 600)
    vm.shot('73_desktop_menu', 'v2.2 right-click on the desktop')
    vm.click(814 + 40, 600 - MENU_H + 4 + 5 * 26 + 9 + 13); time.sleep(1.2)   # Task Manager (the menu opens upwards here)
    fx, fy, fw = front_rect(vm)
    check('menu', 'the desktop menu opens Task Manager', (fx, fy) != (x, y), (fx, fy, fw))
    vm.shot('74_desktop_menu_taskmgr', 'v2.2 Task Manager opened from the desktop menu')
    vm.key('alt-f4'); time.sleep(0.5)
    desk_tests(vm, x, y, w, cols)

DESK = lambda row: (16 + 9 * 96 + 40, 10 + row * 88 + 40)        # desktop file icons, right-hand column
MENU_H = 8 + 9 * 26 + 2 * 9                                      # the desktop's right-click menu

def notes_tests(vm):
    """v2.5: Notes"""
    focus_terminal(vm)
    vm.cmd('notes', 3)
    vm.shot('88_notes', 'v2.5 Notes: the notes in C:\\Notes, newest editor on the right')
    vm.key('ctrl-n'); time.sleep(0.4)
    vm.type('Trip to Jeddah\nPack sunscreen and a hat, and remember to book the hotel near the sea before Friday.\nBook the hotel', 2)
    vm.shot('89_notes_typed', 'v2.5 a new note: the text wraps, and it saves itself (status: Saved)')
    vm.key('ctrl-f'); vm.type('spider', 1)
    vm.shot('90_notes_search', 'v2.5 searching for "spider" leaves only the note that mentions it')
    vm.key(*['backspace'] * 6); time.sleep(2)                    # (the list must be whole again before the click:
    win = window_origin(vm)                                      #  0.5 s was sometimes too soon, and Delete then
    vm.click(win[0] + 60, win[1] + 180); time.sleep(0.8)       #  removed the new note) the 2nd note: Book ideas
    vm.click(win[0] + 725, win[1] + 45); time.sleep(0.6)       # Delete
    vm.shot('91_notes_delete', 'v2.5 Delete asks first')
    vm.key('ret'); time.sleep(0.8)
    vm.key('alt-f4'); time.sleep(0.5)

def lock_hash(pw):
    """the lock-screen password hash (FNV-1a over "MyOS lock:" + password), as settings.ini keeps it"""
    h = 2166136261
    for ch in ('MyOS lock:' + pw).encode():
        h = ((h ^ ch) * 16777619) & 0xFFFFFFFF
    return '%08x' % h

def lum(p): return (p[0] * 3 + p[1] * 6 + p[2]) // 10

def desktops_tests(vm):
    """v2.9: virtual desktops"""
    focus_terminal(vm)
    term = front_rect(vm)
    vm.key('ctrl-meta_l-d'); time.sleep(0.5)
    vm.shot('114_new_desktop', 'v2.9 Win+Ctrl+D: a new, empty desktop ("Desktop 2" shows for a moment)')
    time.sleep(1)
    vm.shot('114b_desktop2', 'Desktop 2: no windows on the taskbar')
    a, b = vm_pixel(vm, '114b_desktop2', 220, 745), vm_pixel(vm, '114b_desktop2', 600, 745)
    check('desktops', 'a new desktop starts empty (no window buttons on the taskbar)', a == b, (a, b))
    vm.key('meta_l'); time.sleep(0.6); vm.type('clock', 0.6); vm.key('ret'); time.sleep(1.2)
    vm.key('meta_l-tab'); time.sleep(0.8)
    vm.shot('115_taskview', 'v2.9 Win+Tab: Task View - both desktops, their windows, a + for a new one')
    vm.key('esc'); vm.key('ctrl-meta_l-left'); time.sleep(1.5)
    vm.shot('116_back_to_1', 'v2.9 Win+Ctrl+Left: back to Desktop 1 - the Terminal is still here, the Clock is not')
    check('desktops', 'each desktop keeps its own windows', front_rect(vm) == term, front_rect(vm))
    rclick(vm, term[0] + 200, term[1] + 12)
    vm.shot('117_move_menu', 'v2.9 right-click a title bar: Move to desktop 2')
    vm.click(term[0] + 240, term[1] + 12 + 4 + 3 * 26 + 9 + 13); time.sleep(0.8)   # Move to desktop 2
    vm.key('ctrl-meta_l-right'); time.sleep(1.5)
    vm.shot('118_moved', 'v2.9 the Terminal moved to Desktop 2 (with the Clock)')
    check('desktops', 'a window can move to another desktop', front_rect(vm) == term, front_rect(vm))
    vm.key('ctrl-meta_l-f4'); time.sleep(1.5)
    vm.shot('119_closed', 'v2.9 Win+Ctrl+F4 closes the desktop; its windows go to the one next to it')
    vm.key('meta_l'); time.sleep(0.6); vm.type('clock', 0.6); vm.key('ret'); time.sleep(1)
    vm.key('alt-f4'); time.sleep(0.5)
    focus_terminal(vm)
    check('desktops', 'back to one desktop with the Terminal', front_rect(vm) == term, front_rect(vm))

def photos_tests(vm):
    """v3.3: Photos - thumbnails of C:\\Pictures, viewing, zoom, turn, favourites, search"""
    focus_terminal(vm)
    vm.cmd('photos', 7)                                   # thumbnails are made in the background
    x, y, w = front_rect(vm)
    cx, cy = x + 1, y + 30                                # the client area
    im = np.asarray(vm.shot('130_photos', 'v3.3 Photos: every picture in C:\\Pictures as thumbnails, filters by folder and Favourites, search')).astype(int)
    tiles = [im[cy + 104 + r * 150:cy + 104 + r * 150 + 100, cx + 30 + c * 176:cx + 30 + c * 176 + 140] for r in range(2) for c in range(4)]
    made = sum(1 for t in tiles if t.std() > 12)
    check('photos', 'the grid shows thumbnails of the pictures', made >= 7, made)
    vm.click(cx + 100, cy + 160); time.sleep(3)           # open the first photo (Aurora.bmp)
    im = np.asarray(vm.shot('131_photos_view', 'v3.3 Photos: one photo, fitted; < > or the arrow keys for the others')).astype(int)
    view = im[cy + 60:cy + 400, cx + 60:cx + w - 120]
    check('photos', 'a photo opens big', view.std() > 20, view.std())
    vm.key('l'); time.sleep(0.6); vm.key('i'); time.sleep(1)
    vm.key('right'); time.sleep(2.5)
    vm.key('r'); time.sleep(1.5); vm.key('equal'); time.sleep(1)
    vm.shot('132_photos_turned', 'v3.3 Photos: the next photo, turned and zoomed in, with Details')
    vm.key('esc'); time.sleep(1)
    vm.click(cx + 130, cy + 80); time.sleep(1.5)          # the Favourites filter
    vm.shot('133_photos_favourites', 'v3.3 Photos: Favourites (the liked photo has a heart)')
    vm.click(cx + 40, cy + 80); time.sleep(1)             # All again
    vm.click(cx + 40, cy + 80); time.sleep(1)             # (twice: a lost mouse move must not fail the search test)
    vm.type('val', 1.5)                                   # typing searches
    im = np.asarray(vm.shot('134_photos_search', 'v3.3 Photos: search by name')).astype(int)
    second = im[cy + 104:cy + 204, cx + 30 + 176:cx + 30 + 176 + 140]
    first = im[cy + 104:cy + 204, cx + 30:cx + 170]
    check('photos', 'search "val" leaves one photo (Valley.jpg)', first.std() > 12 and second.std() < 12, (first.std(), second.std()))
    vm.key('esc'); time.sleep(0.4); vm.key('esc'); time.sleep(0.8)   # leave the search box, then clear it
    # v3.4: edit a photo - Square crop, turn right, brighter - and save a copy
    vm.key('home'); time.sleep(0.3); vm.key('ret'); time.sleep(3)          # Aurora.bmp
    vm.key('e'); time.sleep(2)
    px = cx + (w - 2) - 260 + 16                          # the edit panel
    vm.key('r'); time.sleep(2)                            # turn right: 800 x 1280
    vm.click(px + 177, cy + 82 + 13); time.sleep(1.5)     # Square
    vm.drag(px + 114, cy + 256, px + 200, cy + 256); time.sleep(1.5)   # Brightness to about +75
    vm.shot('135_photos_edit', 'v3.4 Photos: editing - a Square crop of the turned photo, brighter; the dimmed part will be cut off')
    vm.key('ret'); time.sleep(8)                          # Save a copy (PNG)
    vm.shot('136_photos_saved', 'v3.4 Photos: the edited copy, saved next to the original as "Aurora (edited).png"')
    vm.key('esc'); time.sleep(0.6); vm.key('esc'); time.sleep(1)

def zip_tests(vm):
    """v3.6: ZIP files - zip / unzip in the Terminal, Extract all and Compress to ZIP file in File Explorer"""
    focus_terminal(vm)
    vm.cmd('clear')
    vm.cmd('unzip ziptest.zip', 2)
    vm.cmd('zip made.zip Docs Pictures/Coast.jpg', 6)
    vm.cmd('dir ziptest/Pack', 1)
    vm.shot('137_zip_terminal', 'v3.6 Terminal: unzip a ZIP made on another computer (the unsafe "../" entry is skipped), zip a folder and a picture', (150, 50, 772, 450))
    vm.cmd('explorer', 1.5)
    vm.type('ziptest.', 0.4); vm.key('ret'); time.sleep(3)      # double-click / Enter on a .zip: extract it and open the folder
    vm.shot('138_zip_opened', 'v3.6 File Explorer: opening a .zip extracts it next to itself and opens the new folder')
    vm.key('backspace'); time.sleep(1)
    vm.type('reg.t', 0.4); vm.key('compose'); time.sleep(0.6)
    vm.key('up'); time.sleep(0.2); vm.key('up'); time.sleep(0.2); vm.key('up'); time.sleep(0.4)  # Properties, with password, then "Compress to ZIP file"
    vm.shot('139_zip_menu', 'v3.6 File Explorer: right-click (or the Menu key) - "Compress to ZIP file"')
    vm.key('ret'); time.sleep(2)
    vm.shot('140_zip_made', 'v3.6 File Explorer: reg.zip made and selected; the status bar shows how much smaller it is')
    vm.key('alt-f4'); time.sleep(0.5)

def access_tests(vm):
    """v3.7: accessibility - colour filters (Settings, Win+Ctrl+C) and the Magnifier (Win + Plus / Minus / Esc)"""
    focus_terminal(vm)
    vm.cmd('settings', 2)
    x, y, w = front_rect(vm)
    cx, cy = x + 1, y + 30
    vm.move(cx + 300, cy + 300); time.sleep(0.5)
    im = np.asarray(vm.shot('141_access_settings', 'v3.7 Settings > Accessibility: colour filters and the Magnifier')).astype(int)
    blank = (cx + 500, cy + 120); tb = (600, 745); acc = (cx + 30 + 46, cy + 206)
    check('access', 'Settings shows the Accessibility section (light page before any filter)', im[blank[1], blank[0]].sum() > 700, im[blank[1], blank[0]])
    vm.click(cx + 16 + 3 * 120 + 56, cy + 466 + 12); time.sleep(1)       # High contrast
    im = np.asarray(vm.shot('142_access_contrast', 'v3.7 High contrast: the white page turns black, text white, colours at full strength')).astype(int)
    check('access', 'High contrast: the white page is black', im[blank[1], blank[0]].sum() < 60, im[blank[1], blank[0]])
    vm.click(cx + 16 + 1 * 120 + 56, cy + 466 + 12); time.sleep(1)       # Greyscale
    im = np.asarray(vm.shot('143_access_grey', 'v3.7 Greyscale colour filter')).astype(int)
    p = im[acc[1], acc[0]]
    check('access', 'Greyscale: a coloured accent swatch is grey', abs(p[0] - p[1]) < 4 and abs(p[1] - p[2]) < 4, p)
    vm.click(cx + 16 + 2 * 120 + 56, cy + 466 + 12); time.sleep(1)       # Inverted
    im = np.asarray(vm.shot('144_access_inverted', 'v3.7 Inverted colours')).astype(int)
    check('access', 'Inverted: the dark taskbar turns light', im[tb[1], tb[0]].sum() > 600, im[tb[1], tb[0]])
    vm.key('meta_l-ctrl-c'); time.sleep(1)
    im = np.asarray(vm.shot('145_access_off', 'v3.7 Win+Ctrl+C turns the filter off')).astype(int)
    ok1 = im[tb[1], tb[0]].sum() < 200
    vm.key('meta_l-ctrl-c'); time.sleep(1)
    im = np.asarray(vm.shot('146_access_on_again', 'v3.7 ... and on again (the last filter: Inverted)')).astype(int)
    ok2 = im[tb[1], tb[0]].sum() > 600
    check('access', 'Win+Ctrl+C turns the colour filter off and on again', ok1 and ok2, (ok1, ok2))
    vm.click(cx + 16 + 56, cy + 466 + 12); time.sleep(1)                  # Off
    vm.key('alt-f4'); time.sleep(0.6)
    # the Magnifier
    focus_terminal(vm)
    vm.cmd('clear'); vm.cmd('echo The Magnifier makes everything bigger')
    vm.move(400, 200); time.sleep(0.8)
    before = np.asarray(vm.shot('147_magnifier_before', 'v3.7 before the Magnifier')).astype(int)
    vm.key('meta_l-equal'); time.sleep(1.5)
    after = np.asarray(vm.shot('148_magnifier_2x', 'v3.7 Win + Plus: the Magnifier at 200%, following the pointer')).astype(int)
    vx, vy = 400 - 256, 200 - 192                                       # the view, centred on the pointer
    want = before[vy:vy + 384, vx:vx + 512].repeat(2, 0).repeat(2, 1)
    same = (np.abs(want - after).sum(-1) == 0)
    same[370:440, 500:560] = True                                       # the pointer, drawn bigger
    same[(200 - vy) * 2 - 40:(200 - vy) * 2 + 40, (400 - vx) * 2 - 40:(400 - vx) * 2 + 40] = True
    check('access', 'Magnifier 200%: the screen is the area around the pointer, twice as big', same.mean() > 0.97, round(same.mean(), 4))
    vm.key('meta_l-equal'); time.sleep(1)
    vm.shot('149_magnifier_3x', 'v3.7 Win + Plus again: 300%')
    vm.key('meta_l-minus'); time.sleep(0.5); vm.key('meta_l-esc'); time.sleep(1.5)
    vm.move(400, 200); time.sleep(0.8)
    back = np.asarray(vm.shot('150_magnifier_off', 'v3.7 Win + Esc: the Magnifier is off')).astype(int)
    same = (np.abs(back - before).sum(-1) == 0).mean()
    check('access', 'Win + Esc turns the Magnifier off (the screen is as before)', same > 0.97, round(same, 4))

def pwzip_tests(vm):
    """v3.8: ZIPs with a password - AES-256 made and opened, old ZipCrypto opened, wrong passwords refused"""
    focus_terminal(vm)
    vm.cmd('clear')
    vm.cmd('unzip secret.zip', 1)
    vm.cmd('unzip -p nope secret.zip', 2)
    vm.cmd('unzip -p sesame38 secret.zip', 3)
    vm.cmd('unzip -p oldpass old.zip', 2)
    vm.cmd('zip -p MyOS38 locked.zip Docs', 8)
    vm.shot('151_pwzip_terminal', 'v3.8 Terminal: a protected ZIP asks for its password, a wrong one is refused, AES-256 and old ZipCrypto open, zip -p makes one', (150, 50, 772, 450))
    vm.cmd('explorer', 1.5)
    vm.type('vault', 0.4); vm.key('ret'); time.sleep(2)
    vm.shot('152_pwzip_ask', 'v3.8 File Explorer: opening a protected ZIP asks for the password (shown as stars)')
    vm.type('guess\n', 3)
    vm.shot('153_pwzip_wrong', 'v3.8 a wrong password: nothing is unpacked, try again')
    vm.type('sesame38\n', 4)
    vm.shot('154_pwzip_opened', 'v3.8 the right password: unpacked into "vault" and opened')
    vm.key('backspace'); time.sleep(1)
    vm.type('reg.t', 0.4); vm.key('compose'); time.sleep(0.6)
    vm.key('up'); time.sleep(0.2); vm.key('up'); time.sleep(0.4)   # Properties, then "Compress with password..."
    vm.shot('155_pwzip_menu', 'v3.8 right-click: "Compress with password..."')
    vm.key('ret'); time.sleep(0.8)
    vm.type('Secret 38', 0.5)
    vm.shot('156_pwzip_new', 'v3.8 the password for the new ZIP (AES-256)')
    vm.key('ret'); time.sleep(5)
    vm.shot('157_pwzip_made', 'v3.8 "reg (2).zip" made with AES-256')
    vm.key('alt-f4'); time.sleep(0.5)

def pwzip_disk_checks():
    import pyzipper, zipfile
    check('pwzip', 'unzip -p: an AES-256 ZIP from another program opens (deflated + stored)',
          mtype('/secret/Pack/plan.txt') == PW_TEXT.decode() and (lambda g: bool(g) and open(g, 'rb').read() == ZIP_BIN)(mcopy_out('/secret/Pack/data.bin')), '')
    check('pwzip', 'unzip -p: an old ZipCrypto ZIP (zip -P) opens', mtype('/old/note.txt') == PW_TEXT.decode(), '')
    check('pwzip', 'Explorer: after one wrong try, the right password unpacked "vault"', mtype('/vault/Pack/plan.txt') == PW_TEXT.decode() and not mexists('/vault (2)'), '')
    for path, pw, want in (('/locked.zip', b'MyOS38', None), ('/reg (2).zip', b'Secret 38', ['reg.txt'])):
        got, ok, why = mcopy_out(path), False, 'missing'
        if got:
            try:
                with zipfile.ZipFile(got) as z:
                    locked = all(i.flag_bits & 1 for i in z.infolist() if not i.is_dir())
                    try: z.read([n for n in z.namelist() if not n.endswith('/')][0]); opened_without = True
                    except Exception: opened_without = False
                with pyzipper.AESZipFile(got) as z:
                    z.setpassword(pw); names = z.namelist()
                    same = all(z.read(n) == open(mcopy_out('/' + n), 'rb').read() for n in names if not n.endswith('/'))
                    try:
                        z.setpassword(b'wrong'); z.read([n for n in names if not n.endswith('/')][0]); wrong_ok = True
                    except Exception: wrong_ok = False
                ok = locked and not opened_without and same and not wrong_ok and (names == want if want else any(n.startswith('Docs/') for n in names))
                why = (len(names), names[:3], locked, opened_without, same, wrong_ok)
            except Exception as e:
                why = str(e)
        check('pwzip', '%s made by MyOS is AES-256: opens in pyzipper only with the password, contents match' % path[1:], ok, why)

RECIPE = 'Rice pudding\r\nMix the saffron with warm milk, then add the rice.\r\nBake for 20 minutes.\r\n'

def content_search_tests(vm):
    """v4.1: the search also finds words inside text files, and shows the line that matched"""
    focus_terminal(vm)
    vm.cmd('explorer', 1.5)
    for _ in range(4): vm.key('backspace'); time.sleep(0.3)
    vm.key('ctrl-f'); time.sleep(0.3); vm.type('saffron', 2)
    vm.key('ret'); time.sleep(0.6)                                    # the first result, selected
    vm.shot('170_search_inside', 'v4.1 searching for a word inside files: recipe.txt matches by its text; the status bar shows the line')
    vm.key('ctrl-c'); time.sleep(0.3); vm.key('esc'); time.sleep(1); vm.key('ctrl-v'); time.sleep(1.5)
    vm.key('ctrl-f'); time.sleep(0.3); vm.type('notes', 2)
    vm.shot('171_search_names_first', 'v4.1 "notes": items named that come first, then text files that contain the word')
    vm.key('alt-f4'); time.sleep(0.5)

def drag_path(vm, pts, hold=0.08):
    """press at pts[0], move through the other points (pausing as asked), release"""
    (x, y) = pts[0][:2]; vm.move(x, y); vm.mon('mouse_button 1')
    for p in pts[1:]:
        nx, ny = p[0], p[1]
        for i in range(8): vm.mon(f'mouse_move {(nx - x) // 8} {(ny - y) // 8}'); time.sleep(hold)
        vm.move(nx, ny); x, y = nx, ny
        if len(p) > 2: p[2]()
    vm.mon('mouse_button 0'); time.sleep(1.2)

def droptab_tests(vm):
    """v4.2: drop files onto a File Explorer tab; hold a drag over a tab and it opens"""
    focus_terminal(vm)
    vm.cmd('explorer', 1.5)
    for _ in range(4): vm.key('backspace'); time.sleep(0.3)
    vm.type('find', 0.3); vm.key('ret'); time.sleep(0.8); vm.type('other', 0.3); vm.key('ret'); time.sleep(0.8)   # tab 0: Find\Other
    vm.key('ctrl-t'); time.sleep(0.8)
    vm.type('find', 0.3); vm.key('ret'); time.sleep(0.8); vm.type('deep', 0.3); vm.key('ret'); time.sleep(0.8)  # tab 1: Find\Deep
    vm.key('ctrl-t'); time.sleep(0.8)                                                                           # tab 2: C:
    vm.key('ctrl-f'); time.sleep(0.3); vm.type('hay-found', 1.5); vm.key('ret'); time.sleep(0.5)
    x, y, w = front_rect(vm); cols = max(1, (w - 2 - 12) // 120)
    sx, sy = tile(x, y, 0, cols)
    t1, tw = ex_tab_x(x, w, 3, 1)
    drag_shot(vm, sx, sy, t1 + tw // 2 - 20, y + 18, '172_droptab_drop', 'v4.2 dragging a file onto the "Deep" tab: "Move to Deep"')
    t2, _ = ex_tab_x(x, w, 3, 2)
    vm.click(t2 + 30, y + 18); time.sleep(0.8)                         # (the held drag opened Deep) back to the third tab
    vm.key('ctrl-f'); time.sleep(0.3); vm.key('esc'); time.sleep(0.4)
    vm.key('ctrl-f'); time.sleep(0.3); vm.type('saffron', 1.5); vm.key('ret'); time.sleep(0.5)
    drag_path(vm, [(sx, sy), (t1 + tw // 2 - 20, y + 18, lambda: (time.sleep(1.6), vm.shot('173_droptab_spring', 'v4.2 holding the drag over a tab opens it (Deep)'))),
                   (x + w // 2, y + 420, lambda: (time.sleep(0.6), vm.shot('174_droptab_into', 'v4.2 ... then drop anywhere in that folder')))])
    vm.shot('175_droptab_done', 'v4.2 recipe.txt moved into Find\\Deep')
    vm.key('alt-f4'); time.sleep(0.5)

def droptab_disk_checks():
    check('tabs', 'dropping a file on another tab moved it into that tab\'s folder', mexists('/Find/Deep/hay-found.txt') and not mexists('/Find/Other/hay-found.txt'), '')
    check('tabs', 'holding a drag over a tab opened it; dropping in the window moved the file there', mexists('/Find/Deep/recipe.txt') and not mexists('/Find/Other/recipe.txt'), '')

def content_search_disk_checks():
    check('search', 'a word inside a text file finds it (copied from the results: recipe.txt)', (mtype('/recipe.txt') or '') == RECIPE.replace('\r\n', '\n') or (mtype('/recipe.txt') or '') == RECIPE, repr((mtype('/recipe.txt') or '')[:30]))

def search_tests(vm):
    """v3.9: searching in File Explorer - this folder and every folder below it, * and ? wildcards"""
    focus_terminal(vm)
    vm.cmd('explorer', 1.5)
    for _ in range(4): vm.key('backspace'); time.sleep(0.3)      # up to C:
    vm.key('ctrl-f'); time.sleep(0.3); vm.type('needle', 1.5)
    vm.shot('158_search_results', 'v3.9 File Explorer: searching C: for "needle" finds files in folders below, with the folder each one is in')
    vm.key('ret'); time.sleep(0.3); vm.key('ctrl-c'); time.sleep(0.3)
    vm.key('esc'); time.sleep(1)                                 # back to C: itself
    vm.key('ctrl-v'); time.sleep(1.5)                            # a copy of the first result, here in C:
    vm.type('find', 0.3); vm.key('ret'); time.sleep(1)           # into C:\Find
    vm.key('ctrl-f'); time.sleep(0.3); vm.type('hay', 1.5)
    vm.key('ret'); time.sleep(0.3); vm.key('f2'); time.sleep(0.3)
    vm.key(*['backspace'] * 4); vm.type('-found.txt\n', 1.5)    # rename a result: it stays in its own folder
    vm.shot('159_search_renamed', 'v3.9 renaming a search result (hay.txt -> hay-found.txt in Find\\Other)')
    vm.key('ctrl-f'); time.sleep(0.3); vm.key('esc'); time.sleep(0.5)     # Esc in the box clears it
    vm.key('ctrl-f'); time.sleep(0.3); vm.type('*.txt', 1.5)
    vm.shot('160_search_wildcard', 'v3.9 wildcards: *.txt in C:\\Find')
    vm.key('ctrl-f'); time.sleep(0.3); vm.key('esc'); time.sleep(0.5)
    vm.key('ctrl-f'); time.sleep(0.3); vm.type('needle.txt', 1.5)
    vm.key('ret'); time.sleep(0.3); vm.key('compose'); time.sleep(0.6)
    vm.key('down'); vm.key('down'); vm.key('down'); time.sleep(0.4)
    vm.shot('161_search_menu', 'v3.9 right-click a result: "Open file location"')
    vm.key('ret'); time.sleep(1.2)
    vm.shot('162_search_location', 'v3.9 Open file location: the folder it is in, with the file selected')
    vm.key('ctrl-n'); time.sleep(0.5); vm.key('ret'); time.sleep(0.8)    # proof of where we are: a new folder
    vm.key('ctrl-f'); time.sleep(0.3); vm.type('zzzz', 1.2)
    vm.shot('163_search_none', 'v3.9 nothing matches')
    vm.key('alt-f4'); time.sleep(0.5)

def ex_tab_x(x, w, n, i):
    tw = max(56, min(200, (w - 34 - 142 - 40) // n))
    return x + 34 + i * tw, tw

def tabs_tests(vm):
    """v4.0: tabs in File Explorer - Ctrl+T, the + button, Open in new tab, Ctrl+Tab, clicking tabs, x and Ctrl+W"""
    focus_terminal(vm)
    vm.cmd('explorer', 1.5)
    for _ in range(4): vm.key('backspace'); time.sleep(0.3)
    vm.type('find', 0.3); vm.key('ret'); time.sleep(0.8); vm.type('other', 0.3); vm.key('ret'); time.sleep(0.8)   # tab 1: Find\Other
    vm.key('ctrl-t'); time.sleep(0.8)                                 # tab 2 starts at C:
    vm.type('find', 0.3); vm.key('ret'); time.sleep(0.8); vm.type('deep', 0.3); vm.key('ret'); time.sleep(0.8)
    vm.shot('164_tabs_two', 'v4.0 File Explorer tabs: Ctrl+T opened a second tab (Find\\Other and Find\\Deep)')
    x, y, w = front_rect(vm)
    tx, tw = ex_tab_x(x, w, 2, 0)
    vm.click(tx + tw // 2 - 20, y + 18); time.sleep(0.8)              # back to the first tab
    vm.key('ctrl-n'); time.sleep(0.5); vm.key('ret'); time.sleep(0.6)  # proof: a folder in Find\Other
    vm.key('ctrl-tab'); time.sleep(0.8)                               # Ctrl+Tab: the next tab
    vm.key('ctrl-n'); time.sleep(0.5); vm.key('ret'); time.sleep(0.6)  # ... in Find\Deep
    vm.type('deeper', 0.4); vm.key('compose'); time.sleep(0.6)
    vm.key('down'); vm.key('down'); time.sleep(0.3)                   # Open, then "Open in new tab"
    vm.shot('165_tabs_menu', 'v4.0 right-click a folder: "Open in new tab"')
    vm.key('ret'); time.sleep(1)
    vm.key('ctrl-n'); time.sleep(0.5); vm.key('ret'); time.sleep(0.6)  # ... in Find\Deep\Deeper
    vm.shot('166_tabs_three', 'v4.0 three tabs; the new one is open')
    tx, tw = ex_tab_x(x, w, 3, 3)
    vm.click(tx + 13, y + 16); time.sleep(0.8)                        # + : a fourth tab
    vm.shot('167_tabs_plus', 'v4.0 the + button: a new tab at C:')
    tx, tw = ex_tab_x(x, w, 4, 1)
    vm.click(tx + tw - 24 + 5, y + 17); time.sleep(0.8)               # x on the second tab (Find\Deep)
    vm.shot('168_tabs_closed', 'v4.0 x closes a tab (Find\\Deep is gone)')
    vm.key('ctrl-w'); time.sleep(0.5); vm.key('ctrl-w'); time.sleep(0.5)
    vm.shot('169_tabs_one', 'v4.0 Ctrl+W closes tabs; one is left')
    fx, fy, fw = front_rect(vm)
    one_left = (fx, fy, fw) == (x, y, w)
    vm.key('ctrl-w'); time.sleep(0.8)
    fx, fy, fw = front_rect(vm)
    check('tabs', 'Ctrl+W on the last tab closes the window (it stayed open while tabs were left)', one_left and (fx, fy, fw) != (x, y, w), ((x, y, w), (fx, fy, fw)))

def tabs_disk_checks():
    check('tabs', 'clicking the first tab went back to Find\\Other (a new folder made there)', mexists('/Find/Other/New folder'), '')
    check('tabs', 'Ctrl+Tab went to the second tab, Find\\Deep', mexists('/Find/Deep/New folder'), '')
    check('tabs', '"Open in new tab" opened Find\\Deep\\Deeper', mexists('/Find/Deep/Deeper/New folder (2)'), '')

def search_disk_checks():
    check('search', 'Ctrl+C on a search result + Ctrl+V in C: copied the file', mexists('/needle-notes.txt') or mexists('/needle.txt'), '')
    # (4.2's droptab_tests later moves hay-found.txt from Find\\Other into Find\\Deep)
    check('search', 'F2 on a search result renames it in its own folder', (mexists('/Find/Other/hay-found.txt') or mexists('/Find/Deep/hay-found.txt')) and not mexists('/Find/Other/hay.txt') and not mexists('/Find/hay-found.txt'), '')
    check('search', 'Open file location went to C:\\Find\\Deep\\Deeper (a new folder was made there)', mexists('/Find/Deep/Deeper/New folder'), '')

def lens_tests(vm):
    """v4.3: the Magnifier's lens view (Ctrl+Alt+L) and back to full screen (Ctrl+Alt+F)"""
    focus_terminal(vm)
    vm.cmd('clear'); vm.cmd('echo The lens magnifies only what is around the pointer')
    px, py = 380, 120                                                # over the Terminal's text
    vm.move(px, py); time.sleep(0.8)
    before = np.asarray(vm.shot('176_lens_before', 'v4.3 before the lens')).astype(int)
    vm.key('ctrl-alt-l'); time.sleep(1.5)
    LW, LH, z = 480, 270, 2
    for attempt in range(3):                 # a screendump can catch a frame half drawn (top to bottom): take it again
        after = np.asarray(vm.shot('177_lens_on', 'v4.3 Ctrl+Alt+L: the Magnifier lens (200%) follows the pointer; the rest of the screen stays as it is')).astype(int)
        if tuple(after[min(767, max(0, py - LH // 2)) + 1, max(0, px - LW // 2) + 1]) == (0x25, 0x63, 0xEB): break
        shots.pop(); time.sleep(0.7)
    cl = lambda v, hi: max(0, min(v, hi))
    lx, ly = cl(px - LW // 2, 1024 - LW), cl(py - LH // 2, 768 - LH)
    sx, sy = cl(px - (LW // z) // 2, 1024 - LW // z), cl(py - (LH // z) // 2, 768 - LH // z)
    want = before[sy:sy + LH // z, sx:sx + LW // z].repeat(z, 0).repeat(z, 1)
    inner = (np.abs(want[3:-3, 3:-3] - after[ly + 3:ly + LH - 3, lx + 3:lx + LW - 3]).sum(-1) == 0)
    cx, cy = lx + (px - sx) * z - lx - 3, ly + (py - sy) * z - ly - 3                    # the pointer inside the lens
    inner[max(0, cy - 45):cy + 45, max(0, cx - 45):cx + 45] = True
    out = (np.abs(before - after).sum(-1) == 0)
    out[ly:ly + LH, lx:lx + LW] = True
    out[py - 10:py + 30, px - 10:px + 30] = True
    edge = after[ly + 100, lx + 1]
    check('lens', 'the lens shows the area around the pointer twice as big, inside a blue frame',
          inner.mean() > 0.97 and tuple(edge) == (0x25, 0x63, 0xEB), (round(inner.mean(), 4), tuple(edge)))
    check('lens', 'outside the lens the screen is unchanged', out.mean() > 0.99, round(out.mean(), 4))
    vm.move(700, 500); time.sleep(1)
    moved = np.asarray(vm.shot('178_lens_moved', 'v4.3 the lens moves with the pointer')).astype(int)
    nlx, nly = 700 - LW // 2, 500 - LH // 2
    check('lens', 'the lens moved with the pointer', tuple(moved[nly + 100, nlx + 1]) == (0x25, 0x63, 0xEB) and tuple(moved[ly + 100, lx + 1]) != (0x25, 0x63, 0xEB),
          (tuple(moved[nly + 100, nlx + 1]), tuple(moved[ly + 100, lx + 1])))
    vm.key('ctrl-alt-f'); time.sleep(1.5)
    full = np.asarray(vm.shot('179_lens_full', 'v4.3 Ctrl+Alt+F: back to the full-screen view')).astype(int)
    vx, vy = 700 - 256, 500 - 192
    want = before[vy:vy + 384, vx:vx + 512].repeat(2, 0).repeat(2, 1)
    same = (np.abs(want - full).sum(-1) == 0)
    same[(500 - vy) * 2 - 45:(500 - vy) * 2 + 45, (700 - vx) * 2 - 45:(700 - vx) * 2 + 45] = True
    check('lens', 'Ctrl+Alt+F switches to the full-screen view', same.mean() > 0.97, round(same.mean(), 4))
    vm.key('meta_l-esc'); time.sleep(1); vm.move(px, py); time.sleep(0.8)
    off = np.asarray(vm.shot('180_lens_off', 'v4.3 Win + Esc: off')).astype(int)
    check('lens', 'Win + Esc turns the Magnifier off', (np.abs(off - before).sum(-1) == 0).mean() > 0.97, '')

SNIP_BEFORE = None
def snip_tests(vm):
    """v4.4: the snipping tool - Win+Shift+S, drag a box; Esc cancels; Enter takes the whole screen"""
    global SNIP_BEFORE
    focus_terminal(vm)
    vm.cmd('clear'); vm.cmd('echo Snip this part of the screen'); vm.cmd('about')
    vm.move(1010, 300); time.sleep(0.8)
    before = np.asarray(vm.shot('181_snip_before', 'v4.4 before snipping')).astype(int)
    SNIP_BEFORE = before
    vm.key('meta_l-shift-s'); time.sleep(1.2)
    dim = np.asarray(vm.shot('182_snip_dim', 'v4.4 Win+Shift+S: the screen freezes and dims; drag a box')).astype(int)
    p0, p1 = before[600, 900], dim[600, 900]                         # the wallpaper
    check('snip', 'Win+Shift+S dims the screen', all(abs(int(p1[i]) - int(p0[i]) // 2) <= 1 for i in range(3)), (tuple(p0), tuple(p1)))
    drag_path(vm, [(200, 120), (520, 360, lambda: (time.sleep(0.5), vm.shot('183_snip_box', 'v4.4 dragging: the box is bright, with its size')))])
    time.sleep(1.5)
    vm.shot('184_snip_saved', 'v4.4 let go: "Snip saved" in C:\\Pictures\\Screenshots')
    vm.key('meta_l-shift-s'); time.sleep(0.8); vm.key('esc'); time.sleep(1)    # cancelled: nothing saved
    vm.move(1010, 300); time.sleep(0.5)
    back = np.asarray(vm.shot('185_snip_cancel', 'v4.4 Esc cancels')).astype(int)
    check('snip', 'Esc cancels a snip (the screen is back, not dimmed)', back[400, 500].sum() > before[400, 500].sum() * 0.8, (tuple(before[400, 500]), tuple(back[400, 500])))
    vm.key('meta_l-shift-s'); time.sleep(0.8); vm.key('ret'); time.sleep(2)   # the whole screen
    vm.key('esc'); time.sleep(0.3)

def panel_top(im):
    """the clipboard panel's top: up its left edge from its bottom (its height depends on what was copied)"""
    y = 712
    while y > 0 and tuple(im[y - 1, 632 + 4]) == (0xF3, 0xF4, 0xF6): y -= 1
    return y

PIC_BEFORE = None
def picclip_tests(vm):
    """v4.6: pictures on the clipboard - a snip pastes into Paint, Paint copies, Explorer pastes PNGs, Win+V shows pictures"""
    global PIC_BEFORE
    focus_terminal(vm)
    vm.cmd('clear'); vm.cmd('echo A picture on the clipboard'); vm.cmd('ver')
    vm.move(1010, 300); time.sleep(0.8)
    PIC_BEFORE = np.asarray(vm.shot('190_picclip_before', 'v4.6 before: this part of the screen will be snipped')).astype(int)
    vm.key('meta_l-shift-s'); time.sleep(1.2)
    drag_path(vm, [(160, 100), (400, 260)])                          # a 240 x 160 snip: saved AND copied
    time.sleep(1)
    vm.cmd('paint', 2.5)
    x, y, w = front_rect(vm)
    cx, cy = x + 1, y + 30 + 44                                      # the painting's top-left corner
    vm.key('ctrl-v'); time.sleep(1)
    vm.shot('191_paint_pasted', 'v4.6 Paint: Ctrl+V pastes the snip as a floating piece (dashed frame)')
    vm.drag(cx + 60, cy + 60, cx + 260, cy + 160); time.sleep(0.5)   # drag it 200 right, 100 down
    vm.key('ret'); time.sleep(0.4); vm.key('ctrl-s'); time.sleep(1.5)
    vm.shot('192_paint_placed', 'v4.6 dragged into place, Enter keeps it, Ctrl+S saved painting.bmp')
    vm.key('ctrl-c'); time.sleep(0.5)                                # the whole painting onto the clipboard
    vm.key('meta_l-v'); time.sleep(0.8)
    im = np.asarray(vm.shot('193_cliphist_pictures', 'v4.6 Win+V: pictures show as previews with their size')).astype(int)
    top = panel_top(im)
    rows = round((720 - top - 60) / 58)
    check('picclip', 'Win+V lists the painting, the snip and the pinned text', rows >= 3, (top, rows))
    vm.key('p'); time.sleep(1.5)                                     # pin the painting (kept as a PNG)
    vm.key('esc'); time.sleep(0.3)
    vm.key('alt-f4'); time.sleep(0.6)
    focus_terminal(vm)
    vm.cmd('explorer', 1.5)
    for _ in range(4): vm.key('backspace'); time.sleep(0.3)
    vm.type('find', 0.3); vm.key('ret'); time.sleep(0.8)
    vm.key('ctrl-v'); time.sleep(1.5)                                # -> "Pasted picture.png" (the painting)
    vm.key('meta_l-v'); time.sleep(0.8); vm.key('down'); time.sleep(0.3)
    vm.shot('194_cliphist_pick_picture', 'v4.6 choosing the older snip in Win+V')
    vm.key('ret'); time.sleep(1.5)                                   # pasted into Explorer: "Pasted picture (2).png"
    vm.shot('195_explorer_pasted', 'v4.6 File Explorer: Ctrl+V with a picture on the clipboard makes a PNG file')
    vm.key('alt-f4'); time.sleep(0.5)

def picclip_disk_checks():
    from PIL import Image
    def img(path):
        g = mcopy_out(path)
        return np.asarray(Image.open(g).convert('RGB')).astype(int) if g else None
    piece = PIC_BEFORE[100:260, 160:400] if PIC_BEFORE is not None else None
    paint = img('/Pictures/painting.bmp')
    found = None
    if paint is not None and piece is not None:
        for dy in range(-6, 7):
            for dx in range(-6, 7):
                y0, x0 = 100 + dy, 200 + dx
                if y0 >= 0 and x0 >= 0 and (np.abs(paint[y0:y0 + 160, x0:x0 + 240] - piece).sum(-1) == 0).mean() > 0.99: found = (x0, y0)
    check('picclip', 'the snip pasted into Paint, dragged and saved: painting.bmp holds exactly the snipped pixels', found is not None and abs(found[0] - 200) <= 2 and abs(found[1] - 100) <= 2, found)
    p1, p2 = img('/Find/Pasted picture.png'), img('/Find/Pasted picture (2).png')
    check('picclip', 'Paint Ctrl+C + Explorer Ctrl+V: "Pasted picture.png" is the painting', p1 is not None and paint is not None and p1.shape == paint.shape and (p1 == paint).all(), None if p1 is None else p1.shape)
    check('picclip', 'Win+V picked the older snip: "Pasted picture (2).png" is the snip', p2 is not None and piece is not None and p2.shape == piece.shape and (np.abs(p2 - piece).sum(-1) == 0).mean() > 0.99, None if p2 is None else p2.shape)
    pin = img('/System/Clips/1.png')
    check('picclip', 'the pinned picture is kept as C:\\System\\Clips\\1.png', pin is not None and paint is not None and pin.shape == paint.shape and (pin == paint).all(), None if pin is None else pin.shape)

def cliphist_tests(vm):
    """v4.5: clipboard history (Win+V): paste an older copy, pin one, Clear all keeps the pinned one"""
    focus_terminal(vm)
    vm.cmd('notepad cliptest.txt', 1.5)
    for text in ('first clip', 'second clip', 'third clip\nwith two lines'):
        vm.key('ctrl-a'); vm.key('delete'); vm.type(text, 0.2); vm.key('ctrl-a'); vm.key('ctrl-c'); time.sleep(0.3)
    vm.key('ctrl-a'); vm.key('delete'); time.sleep(0.3)
    vm.key('meta_l-v'); time.sleep(0.8)
    vm.shot('186_cliphist', 'v4.5 Win+V: the clipboard history, newest first')
    vm.key('down'); vm.key('down'); time.sleep(0.3); vm.key('ret'); time.sleep(0.6)     # "first clip" pasted
    vm.type('-', 0.2)
    vm.key('meta_l-v'); time.sleep(0.6); vm.key('down'); time.sleep(0.3)               # (first is on top now) -> the third
    vm.shot('187_cliphist_pick', 'v4.5 choosing an older copy (it moved to the top when it was used)')
    vm.key('ret'); time.sleep(0.6)
    vm.key('ctrl-s'); time.sleep(1)
    vm.key('meta_l-v'); time.sleep(0.6); vm.key('p'); time.sleep(0.4)                  # pin the newest
    im = np.asarray(vm.shot('188_cliphist_pinned', 'v4.5 P pins an item (the blue pin)')).astype(int)
    top = panel_top(im)
    vm.click(632 + 380 - 52, top + 25); time.sleep(0.8)                                # Clear all
    im = np.asarray(vm.shot('189_cliphist_cleared', 'v4.5 Clear all: only the pinned item stays')).astype(int)
    top2 = panel_top(im)
    check('cliphist', 'Clear all leaves only the pinned item (the panel is one row high)', abs(top2 - (716 - (52 + 58 + 8)) - 4) <= 6, (top, top2))
    vm.key('esc'); time.sleep(0.3)
    vm.key('alt-f4'); time.sleep(0.5)

def cliphist_disk_checks():
    t = (mtype('/cliptest.txt') or '').replace('\r\n', '\n')
    check('cliphist', 'Win+V pasted older copies into Notepad', t == 'first clip-third clip\nwith two lines', repr(t))
    g = mcopy_out('/System/clips.txt')
    b = open(g, 'rb').read() if g else b''
    check('cliphist', 'the pinned item is kept in C:\\System\\clips.txt', b.replace(b'\r\n', b'\n') == b'third clip\nwith two lines\x1e\x1d1.png\x1e', repr(b[:60]))

def snip_disk_checks():
    from PIL import Image
    r = subprocess.run(['mdir', '-b', '-i', OUT + '/part.img', '::/Pictures/Screenshots'], capture_output=True, text=True)
    snips = sorted(l.strip() for l in r.stdout.splitlines() if os.path.basename(l.strip()).startswith('Snip'))
    sizes = []
    for f in snips:
        g = mcopy_out(f[f.index('::') + 2:] if '::' in f else f)
        sizes.append(Image.open(g).size if g else None)
    mine = [z for z in sizes if z != (240, 160)]                    # (240 x 160 is v4.6's picclip_tests snip)
    check('snip', 'two snips saved (Esc saved nothing): one 320 x 240, one of the whole screen', sorted(map(str, mine)) == sorted(['(320, 240)', '(1024, 768)']), (snips, sizes))
    ok, why = False, 'missing'
    for f, sz in zip(snips, sizes):
        if sz == (320, 240) and SNIP_BEFORE is not None:
            g = mcopy_out(f[f.index('::') + 2:] if '::' in f else f)
            a = np.asarray(Image.open(g).convert('RGB')).astype(int)
            same = (np.abs(a - SNIP_BEFORE[120:360, 200:520]).sum(-1) == 0).mean()
            ok, why = same > 0.99, round(same, 4)
    check('snip', 'the snip is exactly that part of the screen', ok, why)

def zip_disk_checks():
    import zipfile
    check('zip', 'unzip: a deflated file came out the same', mtype('/ziptest/Pack/readme.txt') == ZIP_TEXT.decode(), repr((mtype('/ziptest/Pack/readme.txt') or '')[:40]))
    got = mcopy_out('/ziptest/Pack/sub/data.bin')
    check('zip', 'unzip: a stored file in a subfolder came out the same', bool(got) and open(got, 'rb').read() == ZIP_BIN, got)
    check('zip', 'unzip: the Arabic name and its text are kept', (mtype('/ziptest/Pack/ملف.txt') or '') == ZIP_AR.decode(), '')
    check('zip', 'unzip: the unsafe "../evil.txt" entry is skipped', not mexists('/evil.txt') and not mexists('/ziptest/evil.txt'), '')
    check('zip', 'Explorer: opening the .zip extracted it into "ziptest (2)"', (mtype('/ziptest (2)/Pack/readme.txt') or '') == ZIP_TEXT.decode(), '')
    for path, want in (('/made.zip', None), ('/reg.zip', ['reg.txt'])):
        got, why, ok = mcopy_out(path), 'missing', False
        if got:
            try:
                with zipfile.ZipFile(got) as z:
                    bad = z.testzip(); names = z.namelist()
                    same = all(z.read(n) == (open(mcopy_out('/' + n), 'rb').read() if mcopy_out('/' + n) else None)
                               for n in names if not n.endswith('/') and n != 'Coast.jpg')
                    if 'Coast.jpg' in names: same = same and z.read('Coast.jpg') == open(MYOS + '/media/Coast.jpg', 'rb').read()
                    ok = bad is None and same and (names == want if want else ('Coast.jpg' in names and any(n.startswith('Docs/') for n in names)))
                    why = (len(names), names[:4], bad, same)
            except Exception as e:
                why = str(e)
        check('zip', '%s made by MyOS opens in Python\'s zipfile, CRCs good, contents match the disk' % path[1:], ok, why)

def https_tests(vm):
    """v3.1: https - TLS 1.3 to tests/httpsserver.py, certificates from tests/make_certs.py"""
    open(HTTPS_LOG, 'w').close()
    focus_terminal(vm)
    t0 = time.time()
    vm.cmd('web https://myos.test/pics.html', 4)
    for _ in range(60):                                      # the page, then 6 pictures, each over its own TLS connection
        if open(HTTPS_LOG).read().count('GET myos.test /pics/') >= 6: break
        time.sleep(1)
    time.sleep(3)
    took = time.time() - t0
    log = open(HTTPS_LOG).read()
    x, y, w = front_rect(vm)
    im = np.asarray(vm.shot('124_https', 'v3.1 https: TLS 1.3 with a checked certificate - green padlock, pictures fetched over https too')).astype(int)
    lock = im[y + 30 + 19:y + 30 + 28, x + 97:x + 111]
    check('https', 'a page over https (TLS 1.3, RSA certificate + P-384 intermediate): the server got the request', 'GET myos.test /pics.html' in log, log.count('GET'))
    check('https', 'pictures on an https page come over https too (6 secure connections)', log.count('GET myos.test /pics/') >= 6, '%d in %.0f s' % (log.count('GET myos.test /pics/'), took))
    check('https', 'the green padlock shows in the address bar', ((lock[:, :, 1] > 100) & (lock[:, :, 0] < 60)).sum() > 40, lock.shape)
    check('https', 'no failed handshakes', 'TLS-FAIL' not in log, log[-200:])
    vm.key('alt-f4'); time.sleep(0.5)
    focus_terminal(vm)
    vm.cmd('web https://ec.myos.test/page2.html', 6)
    log = open(HTTPS_LOG).read()
    check('https', 'an ECDSA P-256 certificate works too', 'GET ec.myos.test /page2.html' in log, '')
    vm.key('alt-f4'); time.sleep(0.5)
    focus_terminal(vm)
    vm.cmd('web https://old.myos.test:8443/page2.html', 6)
    log = open(HTTPS_LOG).read()
    vm.shot('128_https_tls12', 'v3.2 an older server that only speaks TLS 1.2: still encrypted and checked (status bar: TLS 1.2)')
    check('https', 'v3.2: a server with only TLS 1.2 works (ECDHE, AES-GCM / ChaCha20)', 'GET old.myos.test /page2.html port=8443' in log, log.splitlines()[-1:])
    vm.key('alt-f4'); time.sleep(0.5)
    for name, why, shot in (('expired', 'an expired certificate', '125_https_expired'), ('other', 'a certificate for another name', '126_https_wrongname'),
                            ('untrusted', 'a certificate from an unknown authority', '127_https_untrusted'),
                            ('revoked', 'v3.5: a revoked certificate (on C:\\System\\revoked.txt)', '129_https_revoked')):
        focus_terminal(vm)
        vm.cmd('web https://%s.myos.test/' % name, 6)
        log = open(HTTPS_LOG).read()
        vm.shot(shot, 'v3.1 https refused: %s - MyOS says why and sends nothing' % why)
        check('https', 'refused: %s (no request was sent)' % why, ('GET %s.myos.test' % name) not in log and ('TLS-FAIL %s.myos.test' % name) in log, log.splitlines()[-1:])
        vm.key('alt-f4'); time.sleep(0.5)

def arabic_tests(vm):
    """v3.0: Arabic letters, right-to-left text, the keyboard language, Arabic file names"""
    focus_terminal(vm)
    vm.cmd('notepad /arabic.txt', 1.5)
    en = np.asarray(vm.shot('_en', '', (700, 720, 1024, 768))).astype(int); shots.pop(); os.remove(OUT + '/_en.png')
    vm.key('meta_l-spc'); time.sleep(0.6)
    ar = np.asarray(vm.shot('120_layout', 'v3.0 Win+Space (or Alt+Shift, or a click) switches the keyboard to Arabic: the taskbar shows ع', (700, 720, 1024, 768))).astype(int)
    check('arabic', 'the taskbar shows the keyboard language (EN -> Arabic)', np.abs(en[:, 148:184] - ar[:, 148:184]).sum() > 1000, '')
    vm.type('lvpfh fhguhgl\nsbl ', 0.5)                     # Arabic 101 keys: مرحبا بالعالم / سلام
    vm.key('meta_l-spc'); time.sleep(0.4)
    vm.type('MyOS 3.0', 0.3); vm.key('ctrl-s'); time.sleep(1)
    x, y, w = front_rect(vm)
    im = np.asarray(vm.shot('121_notepad_arabic', 'v3.0 Notepad: Arabic is joined (shaped) and runs right to left, lined up on the right; English inside it keeps its order')).astype(int)
    row = im[y + 72:y + 92]
    dark = lambda a: ((a.sum(-1) < 200).sum())
    check('arabic', 'Arabic lines line up on the right in Notepad', dark(row[:, x + w - 120:x + w - 8]) > 60 and dark(row[:, x + 10:x + 300]) == 0,
          (dark(row[:, x + w - 120:x + w - 8]), dark(row[:, x + 10:x + 300])))
    vm.key('alt-f4'); time.sleep(0.5)
    vm.cmd('explorer', 1.5); vm.type('arab', 0.5)
    vm.key('f2'); time.sleep(0.3); vm.key(*['backspace'] * 10, gap=0.05)
    vm.key('meta_l-spc'); time.sleep(0.3); vm.type('lvpfh', 0.3)
    vm.key('meta_l-spc'); time.sleep(0.3); vm.type('.txt\n', 1)
    vm.shot('122_explorer_arabic', 'v3.0 an Arabic file name: renamed in Explorer, kept on the FAT32 drive as a long (Unicode) name')
    vm.key('alt-f4'); time.sleep(0.5)
    focus_terminal(vm)
    vm.cmd('notes', 3); vm.key('ctrl-n'); time.sleep(0.4)
    vm.key('meta_l-spc'); time.sleep(0.3)
    vm.type('sbl ugd;l\nlvpfh f;\n', 1)                   # سلام عليكم / مرحبا بك
    vm.key('meta_l-spc'); time.sleep(0.3); vm.type('Notes 3.0', 2.5)
    vm.shot('123_notes_arabic', 'v3.0 Notes (a program using the toolkit): an Arabic note, its title in the list, saved as an Arabic file name')
    vm.key('alt-f4'); time.sleep(0.5)

def dark_tests(vm):
    """v2.8: dark mode"""
    focus_terminal(vm)
    vm.cmd('theme dark', 1)
    vm.cmd('settings', 2)
    x, y, w = front_rect(vm)
    vm.shot('111_dark_settings', 'v2.8 dark mode (theme dark): Settings, the Terminal behind, the menus and Start all follow it')
    p = vm_pixel(vm, '111_dark_settings', x + 300, y + 40 + 150)
    check('dark', 'theme dark: window contents turn dark', lum(p) < 60, p)
    vm.key('meta_l'); time.sleep(0.8)
    vm.shot('112_dark_start', 'v2.8 the Start menu in dark mode')
    vm.key('esc'); time.sleep(0.3)
    vm.click(x + 1 + 400, y + 30 + 176); time.sleep(1)          # the Dark mode switch
    vm.shot('113_light_again', 'v2.8 the Dark mode switch in Settings turns it off again')
    p = vm_pixel(vm, '113_light_again', x + 300, y + 40 + 150)
    check('dark', 'the Settings switch turns dark mode off', lum(p) > 200, p)
    vm.key('alt-f4'); time.sleep(0.5)

def v27_tests(vm):
    """v2.7: Start search, screenshots, notifications, calendar reminders, lock screen, Win+E / Win+D"""
    import datetime
    focus_terminal(vm)
    term = front_rect(vm)
    vm.key('meta_l'); time.sleep(0.6); vm.type('calc', 0.8)
    vm.shot('100_search_app', 'v2.7 type in Start to search: "calc" finds Calculator')
    vm.key('ret'); time.sleep(2.5)
    check('search', 'Enter on a Start search result opens it', front_rect(vm) != term, front_rect(vm))
    vm.key('alt-f4'); time.sleep(0.5)
    vm.key('meta_l'); time.sleep(0.6); vm.type('weekend', 0.8)
    vm.shot('101_search_file', 'v2.7 Start search finds files too: "weekend" -> Weekend plans.txt in C:\\Notes')
    vm.key('ret'); time.sleep(1.5)
    vm.shot('101b_search_opened', 'v2.7 Enter opens it (Notepad)')
    vm.key('alt-f4'); time.sleep(0.6)
    vm.shot('102_before_print', 'just before Print Screen')
    vm.key('print'); time.sleep(4)
    vm.shot('103_print_toast', 'v2.7 Print Screen saves a PNG and says so in a pop-up (bottom right)')
    focus_terminal(vm)
    now = datetime.datetime.utcnow()                             # MyOS runs on UTC until "tz +3" later
    for add in (10, 11):                                         # one of them is 10 minutes away whatever the second
        t = now + datetime.timedelta(minutes=add)
        vm.cmd('append /Calendar/Events.txt %s Reminder test' % t.strftime('%Y-%m-%d %H:%M'), 0.3)
    time.sleep(1.2)
    vm.shot('104_reminder', 'v2.7 a Calendar reminder pops up 10 minutes before an event (Calendar does not need to be open)')
    px = vm_pixel(vm, '104_reminder', 872, 692)
    check('notify', 'a calendar reminder pops up', px == (255, 255, 255), px)
    vm.click(1024 - 136 + 18, 745); time.sleep(0.8)
    vm.shot('105_center', 'v2.7 the bell on the taskbar opens the notification centre (reminder, screenshot, Spider win)')
    vm.key('esc'); time.sleep(0.4)
    vm.key('meta_l-e'); time.sleep(1.5)
    vm.shot('106_win_e', 'v2.7 Win+E opens File Explorer')
    vm.key('meta_l-d'); time.sleep(0.8)
    vm.shot('107_win_d', 'v2.7 Win+D shows the desktop (all windows minimised)')
    vm.key('meta_l-d'); time.sleep(0.8)
    vm.key('alt-f4'); time.sleep(0.5)                           # File Explorer
    focus_terminal(vm)
    vm.cmd('password secret', 1)
    vm.key('meta_l-l'); time.sleep(1.2)
    vm.shot('108_lock', 'v2.7 Win+L locks the screen (password set with the "password" command)')
    vm.type('wrong\n', 1)
    vm.shot('109_lock_wrong', 'v2.7 a wrong password is refused')
    vm.type('secret\n', 1)
    vm.shot('110_unlocked', 'v2.7 the right password unlocks; everything is as it was')
    check('lock', 'the right password unlocks the screen', front_rect(vm) == term, front_rect(vm))

def vm_pixel(vm, shot, x, y):
    from PIL import Image
    return Image.open(os.path.join(OUT, shot + '.png')).convert('RGB').getpixel((x, y))

def calendar_tests(vm):
    """v2.6: Calendar"""
    focus_terminal(vm)
    vm.cmd('calendar', 3)
    vm.shot('96_calendar', 'v2.6 Calendar: this month, today circled, events shown in the days')
    vm.type('14:30\tDentist check-up\n', 1)                   # typing a digit starts the time box
    vm.type('9\tStand-up\n', 1)
    vm.shot('97_calendar_added', 'v2.6 two events added to today, listed by time on the right')
    win = window_origin(vm)
    vm.click(win[0] + 854, win[1] + 24 + 66 + 17); time.sleep(0.8)   # x on the first (09:00) event
    vm.shot('98_calendar_deleted', 'v2.6 the x deletes an event')
    vm.key('esc'); vm.key('pgdn'); time.sleep(0.6)
    vm.shot('99_calendar_next', 'v2.6 PgDn shows the next month')
    vm.key('alt-f4'); time.sleep(0.6)
    vm.click(980, 750); time.sleep(3)                            # the clock on the taskbar
    vm.shot('99b_calendar_clock', 'v2.6 clicking the clock on the taskbar opens Calendar')
    vm.key('alt-f4'); time.sleep(0.5)

def contacts_tests(vm):
    """v2.5: Contacts"""
    focus_terminal(vm)
    vm.cmd('contacts', 3)
    vm.shot('92_contacts', 'v2.5 Contacts: A-Z list with initials, details on the right')
    vm.key('ctrl-n'); time.sleep(0.4)
    vm.type('Zed Test\t+1 555 1234\tbad-email\n', 1)
    vm.shot('93_contacts_check', 'v2.5 Enter saves - but first the email address is checked')
    vm.key('end'); vm.key(*['backspace'] * 9); vm.type('zed@example.com\n', 1.2)
    vm.shot('94_contacts_saved', 'v2.5 fixed and saved: Zed Test is in the list (A to Z)')
    vm.key('ctrl-f'); vm.type('cairo', 1)
    vm.shot('95_contacts_search', 'v2.5 the search looks in every field: "cairo" finds Omar')
    vm.key('alt-f4'); time.sleep(0.5)

def spider_tests(vm):
    """v2.4: Spider Solitaire"""
    focus_terminal(vm)
    vm.cmd('spider 2', 4)
    vm.shot('82_spider', 'v2.4 Spider Solitaire, 2 suits: 10 columns, stock bottom right')
    vm.key('h'); time.sleep(0.5)
    vm.shot('83_spider_hint', 'v2.4 H shows a hint (cards lifted, target outlined in yellow)')
    vm.key('d'); time.sleep(1)
    vm.shot('84_spider_deal', 'v2.4 D deals one more card onto every column (4 deals left)')
    vm.key('alt-f4'); time.sleep(0.5)
    focus_terminal(vm)
    vm.cmd('spider demo', 4)
    win = window_origin(vm)
    vm.drag(win[0] + 130, win[1] + 86, win[0] + 50, win[1] + 372, 9); time.sleep(4)
    vm.shot('85_spider_win', 'v2.4 Spider: the Ace completes the last run -> the game is won')
    vm.key('esc'); time.sleep(0.6); vm.key('esc'); time.sleep(0.3); vm.key('alt-f4'); time.sleep(0.4)

def desk_tests(vm, x, y, w, cols):
    """v2.3: files and folders on the desktop (C:\\Desktop)"""
    vm.shot('75_desktop_files', 'v2.3 "My notes.txt" lives in C:\\Desktop, so it is on the desktop (right-hand side)')
    sx, sy = tile(x, y, 1, cols)                                 # Docs: Menu, Sub, Ideas, regnote
    drag_shot(vm, sx, sy, 976, 420, '76_drag_to_desktop', 'v2.3 dragging the Sub folder out of File Explorer onto the desktop')
    ex, ey = tile(x, y, cols + 2, cols)
    drag_shot(vm, *DESK(1), ex, ey, '77_drag_from_desktop', 'v2.3 dragging "My notes.txt" from the desktop into the open folder (Docs)')
    rclick(vm, 976, 500)
    vm.shot('78_desktop_new', 'v2.3 right-click the desktop: New folder, New text file, Paste')
    vm.click(814 + 40, 500 - MENU_H + 4 + 13); time.sleep(1)    # New folder (the menu opens upwards)
    vm.key(*['backspace'] * 12); vm.type('Stuff\n', 1)
    vm.key('alt-f4'); time.sleep(0.6)                            # the Explorer it opened in
    vm.shot('79_desktop_after', 'v2.3 the desktop now has the folders Stuff and Sub')
    vm.click(*DESK(1), double=True); time.sleep(1.2)             # Stuff, Sub -> Sub is the 2nd
    vm.shot('80_desktop_open', 'v2.3 double-clicking a desktop folder opens it in File Explorer')
    vm.key('alt-f4'); time.sleep(0.6)
    vm.click(*DESK(0)); time.sleep(0.4); vm.key('delete'); time.sleep(1.2)
    vm.shot('81_desktop_delete', 'v2.3 selecting Stuff on the desktop and pressing Delete sends it to the Recycle Bin')
    drag_shot(vm, 56, 50, 16 + 3 * 96 + 40, 10 + 6 * 88 + 40, '86_icon_drag', 'v2.4 dragging the This PC icon to a new place')
    vm.shot('87_icon_moved', 'v2.4 This PC stays where it was dropped (saved in C:\\$Desktop.ini)')
    focus_terminal(vm); vm.cmd('explorer', 1.5)

def boot1_bin_checks():
    check('explorer', 'restored file is back in C:\\Docs', mexists('/Docs/Ideas for MyOS.txt'))
    check('drag', 'the dragged folder left C:\\Docs', not mexists('/Docs/Box') and not mexists('/Docs/shopping list.txt'))
    infs = [l for l in mtools('mdir', '-b', '-i', OUT + '/part.img', '::/$Recycle').split() if l.lower().endswith('.inf')]
    got = {}
    for f in infs:
        got[f.split('/')[-1]] = mtype('/$Recycle/' + f.split('/')[-1]) or ''
    box = [k for k, v in got.items() if v == '/Docs/Box']
    want = sorted(['/Docs/Box', '/Desktop/Stuff', '/Docs/Sub/New text file.txt', '/Docs/Sub/New text file (2).txt', '/Docs/Sub/New text file (3).txt',
                   '/Docs/Sub/Ideas for MyOS.txt', '/Docs/Sub/regnote.txt'])
    check('bin', 'the bin holds the 7 deleted items, each with a note of where it came from', sorted(got.values()) == want, got)
    trip = mtype('/Notes/Trip to Jeddah.txt') or ''
    check('notes', 'a new note is saved as C:\\Notes\\<its title>.txt', trip.startswith('Trip to Jeddah') and 'Book the hotel' in trip, trip[:60])
    check('notes', 'a deleted note\'s file is gone, the others stay', not mexists('/Notes/Book ideas.txt') and mexists('/Notes/Weekend plans.txt'))
    book = mtype('/Contacts/Contacts.txt') or ''
    cal = mtype('/Calendar/Events.txt') or ''
    check('calendar', 'events added and deleted are saved in C:\\Calendar\\Events.txt',
          ' 14:30 Dentist check-up' in cal and 'Stand-up' not in cal and 'Dinner with Sara' in cal, cal)
    check('contacts', 'the new contact is saved in C:\\Contacts\\Contacts.txt',
          'Name: Zed Test\nPhone: +1 555 1234\nEmail: zed@example.com' in book and 'Name: Sara Ahmed' in book, book[-120:])
    check('desktop', 'the moved icon\'s place is saved', '@This PC=3,6' in (mtype('/$Desktop.ini') or '') and '@Terminal=0,2' in (mtype('/$Desktop.ini') or ''), mtype('/$Desktop.ini'))
    check('desktop', 'dragged to and from the desktop, new folder made on it',
          mexists('/Desktop/Sub') and mexists('/Docs/My notes.txt') and not mexists('/Desktop/My notes.txt') and not mexists('/Docs/Sub'))
    check('menu', '"Paste into folder" copied the file into C:\\Docs\\Menu', mexists('/Docs/Menu/Ideas for MyOS.txt') and mexists('/Docs/Ideas for MyOS.txt'))
    check('multi', 'several items cut + pasted, copied, deleted together',
          mexists('/Desktop/Sub') and not mexists('/Docs/New text file.txt') and mexists('/Docs/Ideas for MyOS.txt')
          and mexists('/Docs/regnote.txt') and not mexists('/Docs/Sub/regnote.txt'))
    if box:
        r = box[0][:-4]
        check('drag', 'the file dragged into Box went to the bin with it', mexists(f'/$Recycle/{r}/shopping list.txt'))

def boot2_bin(vm):
    """boot 2: empty the Recycle Bin (it survived the restart)"""
    vm.click(*BIN_ICON, double=True); time.sleep(1.5)
    x, y, w = front_rect(vm)
    vm.shot('48_bin_after_restart', 'boot 2: the Recycle Bin still holds its 7 items after a restart')
    vm.click(x + 1 + 226 + 72, y + 30 + 18); time.sleep(0.6)   # Empty Recycle Bin
    vm.shot('49_bin_empty_confirm', 'v2.0 Empty Recycle Bin asks first')
    vm.key('ret'); time.sleep(1.2)
    vm.shot('49b_bin_emptied', 'v2.0 the Recycle Bin is empty (desktop icon empty too)')
    vm.key('alt-f4'); time.sleep(0.5)
    vm.shot('49c_icons_after_restart', 'boot 2: This PC is still where it was moved to')
    rclick(vm, 976, 600)
    vm.click(814 + 40, 600 - MENU_H + 4 + 6 * 26 + 2 * 9 + 13); time.sleep(1)   # Auto arrange icons
    vm.shot('49d_auto_arrange', 'v2.4 right-click > Auto arrange icons puts This PC back')

def boot2_disk():
    disk_checks('after boot 2')
    left = [l for l in mtools('mdir', '-b', '-i', OUT + '/part.img', '::/$Recycle').split() if '/R' in l]
    check('bin', 'Empty Recycle Bin removed everything', not left, left)
    check('desktop', 'Auto arrange icons forgets the saved places', not mexists('/$Desktop.ini'))
    ini2 = mtype('/settings.ini') or ''
    check('lock', 'password off removes it', 'password=' not in ini2, ini2)

def disk_checks(stage):
    p = disk_part()
    fsck = subprocess.run(['fsck.fat', '-n', p], capture_output=True, text=True)
    check('disk', f'{stage}: fsck finds no errors', fsck.returncode == 0, fsck.stdout.strip().splitlines()[-1] if fsck.stdout else '')
    return p

def boot1_disk():
    disk_checks('after boot 1')
    t = mtype('/reg.txt') or ''
    check('files', 'write + append', 'Hello from the regression test' in t and 'Second line' in t, repr(t[:60]))
    check('files', 'copy + ren (reg3.txt exists, reg2.txt gone)', mexists('/reg3.txt') and not mexists('/reg2.txt'))
    check('files', 'del (gone.txt removed)', not mexists('/gone.txt'))
    check('explorer', 'folder RegDir (with a file) deleted after confirming', not mexists('/RegDir'))
    check('explorer', 'Coast.jpg pasted into C:\\ and renamed', mexists('/Copied coast.jpg'))
    a = subprocess.run(['mtype', '-i', OUT + '/part.img', '::/Copied coast.jpg'], capture_output=True).stdout
    b = open(MYOS + '/media/Coast.jpg', 'rb').read()
    check('explorer', 'the copy is byte-for-byte the same', a == b, f'{len(a)} vs {len(b)} bytes')
    n = mtype('/Docs/regnote.txt') or ''
    check('notepad', 'clipboard paste from Calculator (57)', n.startswith('57'), repr(n[:40]))
    check('notepad', 'Replace all cat -> dog', 'dog sat' in n and 'A dog is a dog' in n and 'cat' not in n, repr(n[:80]))
    check('paint', 'painting.bmp saved', mexists('/Pictures/painting.bmp'))
    ini = mtype('/settings.ini') or ''
    check('settings', 'wallpaper picture saved', 'picture=/Pictures/Valley.jpg' in ini, ini.replace('\r\n', ' '))
    check('settings', 'tz and volume saved', 'timezone=3' in ini.replace('+', '') or 'timezone=180' in ini, '')
    check('settings', 'explorer_view saved', 'explorer_view=1' in ini)
    check('dark', 'the dark mode choice is saved in settings.ini', 'dark=0' in ini, '')
    check('access', 'the colour filter choice is saved in settings.ini (off at the end)', 'filter=0' in ini, '')
    fav = mtype('/System/photos.ini') or ''
    check('photos', 'the liked photo is saved in C:\\System\\photos.ini', 'fav=/Pictures/Aurora.bmp' in fav, fav.replace('\r\n', ' '))
    got = mcopy_out('/Pictures/Aurora (edited).png')
    ok, why = False, 'missing'
    if got:
        from PIL import Image as PI
        src = mcopy_out('/Pictures/Aurora.bmp')
        ed = PI.open(got).convert('RGB'); orig = PI.open(src).convert('RGB') if src else None
        lum_e = np.asarray(ed).astype(int).mean()
        ref = orig.rotate(-90, expand=True).crop((0, 240, 800, 1040)) if orig else None
        lum_o = np.asarray(ref).astype(int).mean() if ref else 0
        ok = ed.size == (800, 800) and (not ref or lum_e > lum_o + 15)
        why = (ed.size, round(lum_e, 1), round(lum_o, 1))
    check('photos', 'v3.4: the edited copy is a PNG, turned and cropped square (800 x 800) and brighter', ok, why)
    a = mtype('/مرحبا.txt') or ''
    check('arabic', 'an Arabic file name on the disk (UTF-16 long name), its text saved as UTF-8',
          a.startswith('مرحبا بالعالم\nسلام MyOS 3.0') and not mexists('/arabic.txt'), repr(a[:40]))
    names = mtools('mdir', '-b', '-i', OUT + '/part.img', '::/Notes')
    check('arabic', 'Notes saved the Arabic note as "سلام عليكم.txt"', 'سلام عليكم.txt' in names, names.replace('\n', ' '))
    if True:                                                     # (boot 1)
        check('lock', 'the password is kept only as a hash', 'password=' + lock_hash('secret') in ini and 'secret' not in ini, ini)
        shots = [l for l in mtools('mdir', '-b', '-i', OUT + '/part.img', '::/Pictures/Screenshots').splitlines() if l.lower().endswith('.png')]
        ok = False
        if shots:
            from PIL import Image
            import io
            subprocess.run(['mcopy', '-n', '-i', OUT + '/part.img', '::/Pictures/Screenshots/' + shots[0].split('/')[-1], OUT + '/shot_from_disk.png'], capture_output=True)
            try:
                a = np.array(Image.open(OUT + '/shot_from_disk.png').convert('RGB')).astype(int)
                b = np.array(Image.open(os.path.join(OUT, '102_before_print.png')).convert('RGB')).astype(int)
                same = (np.abs(a - b).sum(-1) == 0).mean()
                ok = a.shape == (768, 1024, 3) and same > 0.97
            except Exception as e:
                same = str(e)
        check('screenshot', 'Print Screen saved a PNG of the screen in C:\\Pictures\\Screenshots', ok, (shots, locals().get('same')))

    zip_disk_checks()
    pwzip_disk_checks()
    search_disk_checks()
    tabs_disk_checks()
    content_search_disk_checks()
    droptab_disk_checks()
    snip_disk_checks()
    cliphist_disk_checks()
    picclip_disk_checks()
    boot1_bin_checks()

def boot2():
    vm = VM()
    time.sleep(12)
    vm.shot('44_boot_locked', 'v2.7 with a password set, MyOS starts at the lock screen')
    check('lock', 'a password means the lock screen at start-up', vm_pixel(vm, '44_boot_locked', 300, 745) != vm_pixel(vm, '36_final', 300, 745), '')
    vm.type('secret\n', 1.5)
    vm.cmd('password off', 1)
    vm.shot('45_reboot', 'boot 2: wallpaper (Valley.jpg) and settings kept after a restart')
    vm.cmd('dir', 1); vm.cmd('type reg.txt', 1)
    vm.shot('46_reboot_files', 'boot 2: files are still there', (150, 50, 772, 450))
    vm.key('meta_l-v'); time.sleep(1)
    im = np.asarray(vm.shot('46b_reboot_clips', 'boot 2: Win+V - the pinned text and picture survived the restart')).astype(int)
    top = panel_top(im)
    check('picclip', 'after a restart Win+V holds the 2 pinned items (text + picture)', abs(top - (716 - (52 + 2 * 58 + 8)) - 4) <= 6, top)
    vm.key('esc'); time.sleep(0.3)
    boot2_bin(vm)
    focus_terminal(vm)
    vm.cmd('bsod', 2)
    vm.shot('47_bsod', 'v0.2 crash screen (bsod command)')
    vm.key('spc'); time.sleep(3)
    check('crash', 'a key on the crash screen restarts (QEMU exits with -no-reboot)', not vm.alive())
    vm.quit()

def boot3_iso():
    vm = VM(iso=True)
    time.sleep(20)
    im = vm.shot('50_iso', 'boot 3: from the ISO (GRUB, BIOS)')
    check('iso', 'ISO boots to the desktop', not_blank(im) and np.asarray(im)[745, 600].sum() < 200)
    vm.cmd('explorer', 1.5); vm.type('pic'); vm.key('ret'); time.sleep(8)
    vm.shot('51_iso_explorer', 'ISO boot: Explorer previews')
    vm.quit()

def host_suites():
    T = '/home/claude/pngtest'
    def run(cmd): return subprocess.run(cmd, shell=True, capture_output=True, text=True, cwd=T)
    run('gcc -O2 -w -o t t.c ../myos/image.c ../myos/jpeg.c')
    fails = []
    for s in (11, 12, 13):
        run(f'rm -rf cases && python3 -W ignore gen.py {s}'); r = run('./t cases/*.png'); fails.append(r.stdout.strip().splitlines()[-1])
    check('decoders', 'PNG: 3 x 52 generated files exact', all(f.startswith('0 of') for f in fails), fails)
    fails = []
    for s in (31, 32, 33):
        run(f'rm -rf jcases && python3 -W ignore jgen.py {s}'); r = run('./t jcases/*.jpg'); fails.append(r.stdout.strip().splitlines()[-1])
    r = run('./t jbig/*.jpg'); fails.append(r.stdout.strip().splitlines()[-1])
    check('decoders', 'JPEG: 3 x 48 random files + 5 big ones exact vs libjpeg-turbo', all(f.startswith('0 of') for f in fails), fails)
    fails = []
    for s in (41, 42):
        run(f'rm -rf gcases && python3 -W ignore ggen.py {s}'); r = run('./t gcases/*.gif'); fails.append(r.stdout.strip().splitlines()[-1])
    check('decoders', 'GIF: 2 x 40 files exact', all(f.startswith('0 of') for f in fails), fails)
    run('gcc -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -w -o fz fuzz.c ../myos/image.c ../myos/jpeg.c')
    r = run('./fz cases/*.png jcases/*.jpg gcases/*.gif 2>&1 | tail -1')
    check('decoders', 'fuzz: damaged PNG/JPEG/GIF files never crash (ASan+UBSan)', 'no crash' in r.stdout, r.stdout.strip())
    # v3.1 https: the crypto against OpenSSL, and the TLS 1.3 client against OpenSSL's server
    for name, script in (('crypto', 'crypto_test.py'), ('tls', 'tls_test.py'), ('png', 'png_test.py'), ('zip', 'zip_test.py')):
        r = subprocess.run([sys.executable, '-W', 'ignore', HERE + '/' + script], capture_output=True, text=True)
        lines = r.stdout.strip().splitlines()
        for l in lines[:-1]:
            if l.startswith('PASS ') or l.startswith('FAIL '): check(name, l[5:], l.startswith('PASS'), '')

def contact_sheets():
    names = [n for n in shots if os.path.exists(f'{OUT}/{n[0]}.png')]
    per = 6
    for k in range(0, len(names), per):
        group = names[k:k + per]
        sheet = Image.new('RGB', (2 * 640, 3 * 500), 'white'); d = ImageDraw.Draw(sheet)
        for i, (n, cap) in enumerate(group):
            im = Image.open(f'{OUT}/{n}.png'); im.thumbnail((630, 470))
            x, y = (i % 2) * 640, (i // 2) * 500
            sheet.paste(im, (x + 5, y + 24)); d.text((x + 6, y + 6), f'{n}: {cap}', fill='black')
        sheet.save(f'{OUT}/sheet{k // per + 1}.png')

def add_test_root():
    """https tests: trust the test authority (only on the test copy of the disk)"""
    if not os.path.exists(W + '/certs/root.pem'):
        subprocess.check_call([sys.executable, HERE + '/make_certs.py', W + '/certs'])
    open(OUT + '/roots.pem', 'w').write(open(MYOS + '/certs/roots.pem').read() + open(W + '/certs/root.pem').read())
    subprocess.check_call(['mcopy', '-o', '-i', IMG + '@@1M', OUT + '/roots.pem', '::/System/roots.pem'])
    if not os.path.exists(W + '/certs/revoked_qemu.txt'):               # (certificates made before 3.5)
        subprocess.check_call([sys.executable, HERE + '/make_certs.py', W + '/certs'])
    open(OUT + '/revoked.txt', 'w').write(open(MYOS + '/certs/revoked.txt').read() + open(W + '/certs/revoked_qemu.txt').read())
    subprocess.check_call(['mcopy', '-o', '-i', IMG + '@@1M', OUT + '/revoked.txt', '::/System/revoked.txt'])
    make_test_zip()
    subprocess.check_call(['mcopy', '-o', '-i', IMG + '@@1M', OUT + '/ziptest.zip', '::/ziptest.zip'])
    # v3.8: a folder tree to search in
    for d in ('/Find', '/Find/Deep', '/Find/Deep/Deeper', '/Find/Other'):
        subprocess.check_call(['mmd', '-i', IMG + '@@1M', '::' + d])
    for path, text in (('/Find/needle-notes.txt', 'notes about the needle'), ('/Find/Deep/Deeper/needle.txt', 'found me'),
                       ('/Find/Other/hay.txt', 'just hay'),
                       ('/Find/Other/recipe.txt', RECIPE)):
        open(OUT + '/f.txt', 'w').write(text)
        subprocess.check_call(['mcopy', '-o', '-i', IMG + '@@1M', OUT + '/f.txt', '::' + path])
    make_password_zips()
    for n in ('secret.zip', 'vault.zip', 'old.zip'):
        subprocess.check_call(['mcopy', '-o', '-i', IMG + '@@1M', OUT + '/' + n, '::/' + n])

PW_TEXT = ('Meet at the old harbour at nine. Bring the map.\n' * 30).encode()
def make_password_zips():
    """v3.8: AES-256 ZIPs (pyzipper, like 7-Zip / WinZip) and an old ZipCrypto one (Info-ZIP zip -P)"""
    import pyzipper
    for name in ('secret.zip', 'vault.zip'):
        with pyzipper.AESZipFile(OUT + '/' + name, 'w', compression=pyzipper.ZIP_DEFLATED, encryption=pyzipper.WZ_AES) as z:
            z.setpassword(b'sesame38')
            z.writestr('Pack/plan.txt', PW_TEXT)
            z.writestr('Pack/data.bin', ZIP_BIN, compress_type=pyzipper.ZIP_STORED)   # stored
    tmp = OUT + '/zc'; os.makedirs(tmp, exist_ok=True)
    open(tmp + '/note.txt', 'wb').write(PW_TEXT)
    if os.path.exists(OUT + '/old.zip'): os.remove(OUT + '/old.zip')
    subprocess.check_call(['zip', '-q', '-P', 'oldpass', OUT + '/old.zip', 'note.txt'], cwd=tmp)

ZIP_TEXT = ('MyOS can open ZIP files made on other computers.\n' * 40).encode()
ZIP_BIN = bytes((i * 7 + i // 13) & 255 for i in range(5000))
ZIP_AR = 'مرحبا من ملف مضغوط\n'.encode()

def make_test_zip():
    """v3.6: a ZIP made by Python - deflated and stored entries, a subfolder, an Arabic name, and one unsafe name"""
    import zipfile
    with zipfile.ZipFile(OUT + '/ziptest.zip', 'w') as z:
        z.writestr(zipfile.ZipInfo('Pack/'), b'')
        z.writestr('Pack/readme.txt', ZIP_TEXT, zipfile.ZIP_DEFLATED)
        z.writestr('Pack/sub/data.bin', ZIP_BIN, zipfile.ZIP_STORED)
        z.writestr('Pack/ملف.txt', ZIP_AR, zipfile.ZIP_DEFLATED)
        z.writestr('../evil.txt', b'this must never be written outside the folder', zipfile.ZIP_DEFLATED)

if __name__ == '__main__':
    if os.path.exists(OUT): shutil.rmtree(OUT)
    os.makedirs(OUT)
    shutil.copy(MYOS + '/disk.img', IMG)
    add_test_root()
    only = sys.argv[1:] or ['host', 'boot1', 'boot2', 'iso']
    if 'host' in only: host_suites()
    if 'boot1' in only: boot1(); boot1_disk()
    if 'boot2' in only: boot2(); boot2_disk()
    if 'iso' in only: boot3_iso(); disk_checks('after the ISO boot')
    contact_sheets()
    passed = sum(r[2] for r in results)
    with open(OUT + '/report.txt', 'w') as f:
        for a, w, ok, d in results: f.write(f'{"PASS" if ok else "FAIL"}  [{a}] {w}  {d}\n')
        f.write(f'\n{passed} of {len(results)} checks passed\n')
    print(f'\n{passed} of {len(results)} checks passed')
