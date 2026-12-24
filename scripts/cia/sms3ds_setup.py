#!/usr/bin/env python3
"""SMS-3DS Setup: puts the Super Mario Sunshine 3DS port on a 3DS's SD card, from the player's own disc.

A small window. At its first start it asks for the disc image (GMSE01) and remembers it; the window
is then decorated with the disc's own title logo and Shine Sprite (nothing of the game ships with the
port). It asks where the SD card is: a folder on this computer (the card in a reader) or the 3DS
itself over FTP (an FTP server app running on the console, as ftpd). It then puts there whatever is
missing:
- sms/GMSE01.iso, the disc image the game reads;
- sms/etc1/etc1.pak, the texture pack (texprep; else the game makes it at its first start);
- sms/maps/maps.pak, the bottom screen's maps (mapprep; else the game makes them at its first start,
  in about 5 minutes);
- sms/settings.txt, the game's default settings;
- the game: 3ds/sms3ds/sms3ds.3dsx (Homebrew Launcher) or cias/sms3ds.cia (to install with FBI),
  asking which when neither is there.

Started from the kit's top folder: SMS-3DS Setup.bat (Windows), SMS-3DS Setup.command (macOS) or
SMS-3DS Setup.sh (Linux); this file and everything it uses are in app/.

Needs Python 3.8 or newer with tkinter (python.org's installers have it; Linux: python3-tk). Uses the tools
(makerom, bannertool, texprep, mapprep) from tools/<windows|macos|linux>/ or the PATH.
"""
import ftplib
import json
import os
import queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import build_cia  # noqa: E402
import gcdisc  # noqa: E402

CONFIG = os.path.join(HERE, 'setup.json')
WORK = os.path.join(HERE, 'output', 'setup')
APP = build_cia.APP

# Where the game looks for its files on the SD card.
ISO, PACK, SETTINGS = 'sms/GMSE01.iso', 'sms/etc1/etc1.pak', 'sms/settings.txt'
MAPS = 'sms/maps/maps.pak'
TDSX, CIA = '3ds/%s/%s.3dsx' % (APP, APP), 'cias/%s.cia' % APP

TEMPLATE = os.path.join(HERE, APP + '-template.cia')


def cia_possible():
    """The CIA is made in Python from the release's template; without one, makerom and bannertool."""
    return os.path.isfile(TEMPLATE) or bool(tool('makerom') and tool('bannertool'))


SKY, SKY_DARK, INK = '#5aa0e6', '#2a62b0', '#ffffff'


def human(n):
    for unit in ('bytes', 'KB', 'MB', 'GB'):
        if n < 1024 or unit == 'GB':
            return ('%d %s' % (n, unit)) if unit == 'bytes' else ('%.1f %s' % (n, unit))
        n /= 1024


def tool(name):
    """A tool's path if it is there and this computer lets it run, else None. Windows' Smart App
    Control blocks programs it has no reputation for (unsigned ones, as makerom and bannertool)."""
    p = build_cia.find_tool(name, os.path.join(HERE, 'tools'), needed=False)
    if not p:
        return None
    try:
        subprocess.run([p], capture_output=True, timeout=20,
                       creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    except (OSError, subprocess.SubprocessError):
        return None
    return p


# --- where the files go: a folder (the SD card in a reader) or the 3DS over FTP ----------------

class Folder:
    def __init__(self, root):
        self.root = root

    def __str__(self):
        return self.root

    def size(self, rel):
        p = os.path.join(self.root, *rel.split('/'))
        return os.path.getsize(p) if os.path.isfile(p) else None

    def put(self, local, rel, progress):
        dst = os.path.join(self.root, *rel.split('/'))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        part = dst + '.part'
        total, done = os.path.getsize(local), 0
        with open(local, 'rb') as src, open(part, 'wb') as out:
            while True:
                chunk = src.read(4 << 20)
                if not chunk:
                    break
                out.write(chunk)
                done += len(chunk)
                progress(done, total)
        os.replace(part, dst)

    def close(self):
        pass


class Ftp:
    """The 3DS's FTP server (ftpd and the like): anonymous, passive."""

    def __init__(self, host, port):
        self.host, self.port = host, port
        self.ftp = ftplib.FTP()
        self.ftp.connect(host, port, timeout=15)
        self.ftp.login()
        self.ftp.set_pasv(True)
        self.ftp.voidcmd('TYPE I')

    def __str__(self):
        return 'ftp://%s:%d' % (self.host, self.port)

    def size(self, rel):
        try:
            return self.ftp.size('/' + rel)
        except ftplib.all_errors:
            pass
        # Servers without SIZE: is it in its folder's listing?
        folder, name = os.path.split('/' + rel)
        try:
            return 0 if name in [os.path.basename(n) for n in self.ftp.nlst(folder or '/')] else None
        except ftplib.all_errors:
            return None

    def put(self, local, rel, progress):
        parts = rel.split('/')
        for i in range(1, len(parts)):
            try:
                self.ftp.mkd('/' + '/'.join(parts[:i]))
            except ftplib.all_errors:
                pass  # (there already)
        dst = '/' + rel
        part = dst + '.part'
        total, done = os.path.getsize(local), [0]

        def sent(chunk):
            done[0] += len(chunk)
            progress(done[0], total)

        with open(local, 'rb') as src:
            self.ftp.storbinary('STOR ' + part, src, blocksize=256 << 10, callback=sent)
        # The SD card refuses a rename onto a file that is there: the old one goes first.
        try:
            self.ftp.delete(dst)
        except ftplib.all_errors:
            pass
        self.ftp.rename(part, dst)

    def close(self):
        try:
            self.ftp.quit()
        except ftplib.all_errors:
            pass


# --- the window ----------------------------------------------------------------------------------

class Setup:
    def __init__(self, root):
        self.root = root
        self.cfg = self.load_config()
        self.disc = None
        self.images = {}
        self.events = queue.Queue()
        self.busy = False

        root.title('SMS-3DS Setup')
        root.configure(bg=SKY)
        root.minsize(560, 520)
        style = ttk.Style(root)
        style.theme_use('clam')
        style.configure('TFrame', background='#f4f8fd')
        style.configure('TLabel', background='#f4f8fd', font=('Segoe UI', 10))
        style.configure('Head.TLabel', font=('Segoe UI', 12, 'bold'))
        style.configure('Note.TLabel', foreground='#556070', font=('Segoe UI', 9))
        style.configure('TRadiobutton', background='#f4f8fd', font=('Segoe UI', 10))
        style.configure('TCheckbutton', background='#f4f8fd', font=('Segoe UI', 10))
        style.configure('Go.TButton', font=('Segoe UI', 11, 'bold'), padding=(16, 6))

        self.header = tk.Label(root, bg=SKY, fg=INK, text='Super Mario Sunshine for New 3DS',
                               font=('Segoe UI', 18, 'bold'), height=4)
        self.header.pack(fill='x')
        self.body = ttk.Frame(root, padding=18)
        self.body.pack(fill='both', expand=True)
        self.root.after(100, self.pump)

        iso = self.cfg.get('iso')
        if iso and os.path.isfile(iso) and self.open_disc(iso, quiet=True):
            self.page_destination()
        else:
            self.page_iso()

    # settings kept between runs (next to this script)
    def load_config(self):
        try:
            with open(CONFIG) as f:
                return json.load(f)
        except (OSError, ValueError):
            return {}

    def save_config(self):
        try:
            with open(CONFIG, 'w') as f:
                json.dump(self.cfg, f, indent=2)
        except OSError:
            pass

    def clear(self):
        for w in self.body.winfo_children():
            w.destroy()

    # --- the disc ---
    def open_disc(self, iso, quiet=False):
        try:
            disc = gcdisc.Disc(iso)
        except Exception as e:  # not a GameCube image at all
            if not quiet:
                messagebox.showerror('Not a disc image', 'That file could not be read as a GameCube disc '
                                     'image:\n\n%s' % e)
            return False
        if disc.game_id != 'GMSE01':
            if not quiet:
                messagebox.showerror('Wrong game', 'That disc image is %s, not Super Mario Sunshine (USA, '
                                     'GMSE01).' % (disc.game_id or 'unknown'))
            return False
        self.disc = disc
        self.cfg['iso'] = iso
        self.save_config()
        self.decorate()
        return True

    def decorate(self):
        """The header and the window's icon from the disc: its title logo and the HUD's Shine Sprite."""
        os.makedirs(WORK, exist_ok=True)
        banner, icon = os.path.join(WORK, 'banner.png'), os.path.join(WORK, 'icon.png')
        try:
            if not (os.path.isfile(banner) and os.path.isfile(icon)):
                gcdisc.write_png(banner, build_cia.make_banner(self.disc))
                gcdisc.write_png(icon, build_cia.make_icon(self.disc))
            self.images['banner'] = tk.PhotoImage(file=banner).zoom(2, 2)
            self.images['icon'] = tk.PhotoImage(file=icon)
        except Exception:
            return  # plain header: the art is only decoration
        self.header.configure(image=self.images['banner'], text='', height=256)
        self.root.iconphoto(True, self.images['icon'])

    def page_iso(self):
        self.clear()
        ttk.Label(self.body, text='Your disc image', style='Head.TLabel').pack(anchor='w')
        ttk.Label(self.body, wraplength=500, justify='left',
                  text='For legal reasons we cannot provide Nintendo\'s game data. You MUST provide your own '
                       'legally dumped Super Mario Sunshine (USA region) 1.4GB ISO file. It will be copied to the '
                       '3DS, and the port reads directly from it. The port will not play without it.'
                  ).pack(anchor='w', pady=(4, 12))
        ttk.Button(self.body, text='Choose the disc image...', command=self.choose_iso,
                   style='Go.TButton').pack(anchor='w')

    def choose_iso(self):
        p = filedialog.askopenfilename(title='Your Super Mario Sunshine disc image (GMSE01)',
                                       filetypes=[('Disc image', '*.iso *.gcm'), ('All files', '*.*')])
        if p and self.open_disc(p):
            self.page_destination()

    # --- where the SD card is ---
    def page_destination(self):
        self.clear()
        ttk.Label(self.body, text='Where is your 3DS\'s SD card?', style='Head.TLabel').pack(anchor='w')
        self.dest_kind = tk.StringVar(value=self.cfg.get('dest', 'folder'))
        self.folder = tk.StringVar(value=self.cfg.get('folder', ''))
        self.host = tk.StringVar(value=self.cfg.get('host', ''))
        self.port = tk.StringVar(value=str(self.cfg.get('port', 5000)))

        ttk.Radiobutton(self.body, text='In this computer (a card reader)', value='folder',
                        variable=self.dest_kind).pack(anchor='w', pady=(10, 0))
        row = ttk.Frame(self.body)
        row.pack(fill='x', padx=(24, 0))
        ttk.Entry(row, textvariable=self.folder).pack(side='left', fill='x', expand=True)
        ttk.Button(row, text='Browse...', command=self.choose_folder).pack(side='left', padx=(6, 0))

        ttk.Radiobutton(self.body, text='In the 3DS, over Wi-Fi (an FTP server app running on it, as ftpd)',
                        value='ftp', variable=self.dest_kind).pack(anchor='w', pady=(12, 0))
        row = ttk.Frame(self.body)
        row.pack(fill='x', padx=(24, 0))
        ttk.Label(row, text='IP address').pack(side='left')
        ttk.Entry(row, textvariable=self.host, width=16).pack(side='left', padx=(6, 12))
        ttk.Label(row, text='Port').pack(side='left')
        ttk.Entry(row, textvariable=self.port, width=6).pack(side='left', padx=(6, 0))
        ttk.Label(self.body, style='Note.TLabel', wraplength=500, justify='left',
                  text='The FTP app shows both on the 3DS\'s screen. Over Wi-Fi the disc image (1.4 GB) takes '
                       'a while: a card reader is much faster for it.').pack(anchor='w', padx=(24, 0), pady=(4, 0))

        bar = ttk.Frame(self.body)
        bar.pack(fill='x', side='bottom')
        ttk.Button(bar, text='Another disc image...', command=self.page_iso).pack(side='left')
        ttk.Button(bar, text='Check', style='Go.TButton', command=self.check).pack(side='right')

    def choose_folder(self):
        p = filedialog.askdirectory(title='Your 3DS\'s SD card (its top folder)')
        if p:
            self.folder.set(p)
            self.dest_kind.set('folder')

    def connect(self):
        if self.dest_kind.get() == 'folder':
            root = self.folder.get().strip()
            if not root or not os.path.isdir(root):
                raise ValueError('Choose the SD card\'s folder first.')
            if not any(os.path.isdir(os.path.join(root, d)) for d in ('Nintendo 3DS', '3ds', 'luma')):
                if not messagebox.askyesno('Is this the SD card?', '%s has no "Nintendo 3DS", "3ds" or "luma" '
                                           'folder, as a 3DS\'s SD card has. Use it anyway?' % root):
                    raise ValueError(None)
            self.cfg.update(dest='folder', folder=root)
            self.save_config()
            return Folder(root)
        host = self.host.get().strip()
        try:
            port = int(self.port.get())
        except ValueError:
            raise ValueError('The port is a number, as 5000.')
        if not host:
            raise ValueError('Type the 3DS\'s IP address, as its FTP app shows it.')
        self.cfg.update(dest='ftp', host=host, port=port)
        self.save_config()
        try:
            return Ftp(host, port)
        except (OSError, ftplib.all_errors) as e:
            raise ValueError('Could not reach the 3DS at %s:%d (%s). Is its FTP app running, and on the same '
                             'Wi-Fi as this computer?' % (host, port, e))

    def check(self):
        try:
            dest = self.connect()
        except ValueError as e:
            if e.args[0]:
                messagebox.showerror('SMS-3DS Setup', e.args[0])
            return
        self.dest = dest
        have = {rel: dest.size(rel) for rel in (ISO, PACK, MAPS, SETTINGS, TDSX, CIA)}
        self.page_plan(have)

    # --- what will be done ---
    def page_plan(self, have):
        self.clear()
        iso_size = os.path.getsize(self.cfg['iso'])
        ttk.Label(self.body, text='On %s' % self.dest, style='Head.TLabel').pack(anchor='w')
        self.todo = []

        def line(ok, text):
            ttk.Label(self.body, text=('✔  ' if ok else '•  ') + text).pack(anchor='w', pady=1)

        iso_ok = have[ISO] == iso_size
        line(iso_ok, 'Disc image: there' if iso_ok else
             'Disc image: copy it (%s)%s' % (human(iso_size), ', replacing a different one' if have[ISO] else ''))
        if not iso_ok:
            self.todo.append('iso')
        pack_ok = bool(have[PACK])
        line(pack_ok, 'Texture pack: there' if pack_ok else 'Texture pack: make it from the disc and copy it (21 MB)')
        if not pack_ok:
            self.todo.append('pack')
        maps_ok = bool(have[MAPS])
        line(maps_ok, 'Maps: there' if maps_ok else 'Maps: draw them from the disc and copy them (39 MB)')
        if not maps_ok:
            self.todo.append('maps')
        if not have[SETTINGS]:
            line(False, 'Settings: copy the default settings.txt')
            self.todo.append('settings')
        else:
            line(True, 'Settings: there (kept as they are)')

        self.game = tk.StringVar(value='')
        self.update_game = tk.BooleanVar(value=False)
        self.game_there = not (have[TDSX] is None and have[CIA] is None)
        if not self.game_there:
            ttk.Label(self.body, text='The game: which kind?', style='Head.TLabel').pack(anchor='w', pady=(14, 2))
            self.game.set(self.cfg.get('game', '3dsx'))
            self.cia_ok = cia_possible()
            for value, name, note in (
                    ('cia', 'CIA: an app on the HOME Menu',
                     'Installed like any 3DS app (with FBI, once), then started from the HOME Menu, with its own '
                     'icon and banner made from your disc.'),
                    ('3dsx', '3DSX: a homebrew app',
                     'Started from the Homebrew Launcher each time; nothing to install.')):
                blocked = value == 'cia' and not self.cia_ok
                if blocked:
                    note = ('Not on this computer: it needs makerom and bannertool, and %s. The 3DSX works '
                            'the same in the game.' % ('Windows blocks them (Smart App Control)' if os.name == 'nt'
                                                        else 'they are missing or cannot run'))
                    if self.game.get() == 'cia':
                        self.game.set('3dsx')
                ttk.Radiobutton(self.body, text=name, value=value, variable=self.game,
                                state='disabled' if blocked else 'normal').pack(anchor='w')
                ttk.Label(self.body, text=note, style='Note.TLabel', wraplength=480,
                          justify='left').pack(anchor='w', padx=(24, 0), pady=(0, 4))
        else:
            kinds = [k for k, rel in (('3dsx', TDSX), ('cia', CIA)) if have[rel] is not None]
            line(True, 'The game: there (%s)' % ' and '.join(k.upper() for k in kinds))
            self.game.set(kinds[0])
            if kinds == ['cia'] and not cia_possible():
                self.game.set('3dsx')  # (an update as a CIA can't be built here: the 3DSX instead)
            ttk.Checkbutton(self.body, text='Replace it with this version', variable=self.update_game).pack(
                anchor='w', padx=(24, 0))

        bar = ttk.Frame(self.body)
        bar.pack(fill='x', side='bottom')
        ttk.Button(bar, text='Back', command=self.back).pack(side='left')
        ttk.Button(bar, text='Start', style='Go.TButton', command=self.start).pack(side='right')

    def back(self):
        self.dest.close()
        self.page_destination()

    # --- doing it ---
    def start(self):
        todo = list(self.todo)
        game = self.game.get()
        if not self.game_there or self.update_game.get():
            todo.append(game)
            self.cfg['game'] = game
            self.save_config()
        if not todo:
            messagebox.showinfo('SMS-3DS Setup', 'Everything is already there.')
            return
        self.clear()
        ttk.Label(self.body, text='Working on %s' % self.dest, style='Head.TLabel').pack(anchor='w')
        self.step = ttk.Label(self.body, text='')
        self.step.pack(anchor='w', pady=(8, 2))
        self.bar = ttk.Progressbar(self.body, maximum=1000)
        self.bar.pack(fill='x')
        self.log = tk.Text(self.body, height=10, font=('Consolas', 9), relief='flat', bg='#eef3f9')
        self.log.pack(fill='both', expand=True, pady=(10, 0))
        self.busy = True
        threading.Thread(target=self.work, args=(todo,), daemon=True).start()

    def say(self, text):
        self.events.put(('log', text))

    def work(self, todo):
        try:
            for item in todo:
                getattr(self, 'do_' + item)()
            self.events.put(('done', todo))
        except SystemExit as e:  # build_cia's errors
            self.events.put(('fail', str(e.code)))
        except Exception as e:
            self.events.put(('fail', '%s: %s' % (type(e).__name__, e)))

    def copy(self, local, rel, what):
        t0 = time.time()

        def progress(done, total):
            dt = max(time.time() - t0, 0.001)
            rate = done / dt
            left = (total - done) / rate if rate else 0
            self.events.put(('progress', done / max(total, 1),
                             '%s: %s of %s, %s/s, %d:%02d left' % (what, human(done), human(total), human(rate),
                                                                   left // 60, left % 60)))

        self.dest.put(local, rel, progress)
        self.say('%s: copied to %s (%s, %.0f s)' % (what, rel, human(os.path.getsize(local)), time.time() - t0))

    def do_iso(self):
        self.copy(self.cfg['iso'], ISO, 'Disc image')

    def do_settings(self):
        self.copy(os.path.join(HERE, 'settings.txt'), SETTINGS, 'Settings')

    def do_pack(self):
        texprep = tool('texprep')
        if not texprep:
            self.say('Texture pack: texprep is missing or blocked here: the game will make it at its first start')
            return
        self.events.put(('progress', None, 'Texture pack: making it from your disc...'))
        out = tempfile.mkdtemp(prefix='sms3ds-pack-')
        try:
            r = subprocess.run([texprep, self.cfg['iso'], out], capture_output=True, text=True,
                               creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
            if r.returncode != 0:
                self.say('Texture pack: could not be made (%s): the game will make it at its first start'
                         % (r.stderr.strip().splitlines() or ['?'])[-1])
                return
            self.say('Texture pack: ' + r.stdout.strip().splitlines()[0].replace('texprep: ', ''))
            self.copy(os.path.join(out, 'etc1.pak'), PACK, 'Texture pack')
        finally:
            shutil.rmtree(out, ignore_errors=True)

    def do_maps(self):
        mapprep = tool('mapprep')
        if not mapprep:
            self.say('Maps: mapprep is missing or blocked here: the game will draw them at its first start '
                     '(about 5 minutes)')
            return
        self.events.put(('progress', None, 'Maps: drawing them from your disc...'))
        out = tempfile.mkdtemp(prefix='sms3ds-maps-')
        try:
            made, said = build_cia.make_maps(mapprep, self.cfg['iso'], out,
                                             getattr(subprocess, 'CREATE_NO_WINDOW', 0))
            if not made:
                self.say('Maps: could not be made (%s): the game will draw them at its first start' % said)
                return
            self.say('Maps: ' + said)
            self.copy(made, MAPS, 'Maps')
        finally:
            shutil.rmtree(out, ignore_errors=True)

    def art(self, cia):
        bannertool = tool('bannertool') if cia else None
        self.events.put(('progress', None, 'The game: making its icon%s from your disc...' %
                         (', banner and banner sound' if cia else '')))
        return build_cia.make_art(self.disc, os.path.join(WORK, 'art'), bannertool,
                                  os.path.join(HERE, APP + '.3dsx'), cia=cia)

    def do_3dsx(self):
        icn, _ = self.art(cia=False)
        out = os.path.join(WORK, APP + '.3dsx')
        build_cia.patch_3dsx_icon(os.path.join(HERE, APP + '.3dsx'), out, icn)
        self.copy(out, TDSX, 'The game (3DSX)')

    def do_cia(self):
        out = os.path.join(WORK, APP + '.cia')
        if os.path.isfile(TEMPLATE):
            self.events.put(('progress', None, 'The game: making the CIA with your disc\'s icon, banner and sound...'))
            build_cia.cia_from_template(TEMPLATE, self.disc, os.path.join(HERE, APP + '.3dsx'), out,
                                        os.path.join(WORK, 'art'))
            self.copy(out, CIA, 'The game (CIA)')
            return
        icn, bnr = self.art(cia=True)
        makerom = tool('makerom')
        self.events.put(('progress', None, 'The game: building the CIA...'))
        build_cia.make_cia(makerom, os.path.join(HERE, APP + '.elf'), os.path.join(HERE, APP + '.rsf'),
                           icn, bnr, build_cia.title_version(), out)
        self.copy(out, CIA, 'The game (CIA)')

    def pump(self):
        """The worker's news, on the window's thread."""
        try:
            while True:
                ev = self.events.get_nowait()
                if ev[0] == 'log':
                    self.log.insert('end', ev[1] + '\n')
                    self.log.see('end')
                elif ev[0] == 'progress':
                    self.step.configure(text=ev[2])
                    if ev[1] is None:
                        self.bar.configure(mode='indeterminate')
                        self.bar.start(15)
                    else:
                        self.bar.stop()
                        self.bar.configure(mode='determinate', value=int(ev[1] * 1000))
                elif ev[0] in ('done', 'fail'):
                    self.busy = False
                    self.bar.stop()
                    self.dest.close()
                    if ev[0] == 'fail':
                        self.step.configure(text='Stopped.')
                        messagebox.showerror('SMS-3DS Setup', ev[1])
                    else:
                        self.finished(ev[1])
        except queue.Empty:
            pass
        self.root.after(100, self.pump)

    def finished(self, todo):
        self.bar.configure(mode='determinate', value=1000)
        self.step.configure(text='Done.')
        steps = []
        if 'cia' in todo:
            steps.append('Install the game: on the 3DS, open FBI, choose SD → cias → %s.cia → Install CIA. '
                         'It then starts from the HOME Menu. (The .cia carries art and music from your disc: '
                         'please don\'t share it.)' % APP)
        elif '3dsx' in todo:
            steps.append('Start the game from the Homebrew Launcher (%s).' % APP)
        else:
            steps.append('Start the game as before.')
        self.say('')
        for s in steps:
            self.say(s)
        bar = ttk.Frame(self.body)
        bar.pack(fill='x', pady=(8, 0))
        ttk.Button(bar, text='Close', style='Go.TButton', command=self.root.destroy).pack(side='right')
        ttk.Button(bar, text='Another SD card', command=self.page_destination).pack(side='left')


def main():
    root = tk.Tk()
    app = Setup(root)

    def closing():
        if app.busy and not messagebox.askyesno('SMS-3DS Setup', 'It is still copying. Stop and close?'):
            return
        root.destroy()

    root.protocol('WM_DELETE_WINDOW', closing)
    root.mainloop()


if __name__ == '__main__':
    main()
