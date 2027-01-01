"""Run real menu tests with a disposable profile and compositor or an opt-in Windows desktop."""

import contextlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time


def wait_for(check, description, timeout=12):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(0.05)
    raise AssertionError(f"Timed out waiting for {description}")


def skip(reason):
    print(f"SKIP: {reason}")
    sys.exit(77)


@contextlib.contextmanager
def running(args, **kwargs):
    process = subprocess.Popen(args, **kwargs)
    try:
        yield process
    finally:
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def sample(pixel):
    # The 36 pixels to the left of the panel cover the transparent edge and shadow.
    # Both lines contain spaces at the sample column, away from the caret and text.
    return ([pixel(x, 300)[0] for x in range(414, 450)],
            pixel(550, 102), pixel(550, 121))


def check_menu(desktop):
    before, first, second = desktop.sample()
    assert len(set(before)) == 1 and before[0] > 200, before
    desktop.open_menu()
    shadow, _, _ = desktop.sample()
    assert shadow[0] == before[0] and 0 < min(shadow) < before[0], shadow
    assert len(set(shadow)) >= 5, shadow
    desktop.select_all()
    after, one, two = desktop.sample()
    assert after == before, after
    assert one == two and one != first and two != second and one[0] < one[2], (one, two)
    print(f"Native popup, {len(set(shadow))} shadow shades, restored backdrop, both lines selected")


def test_native(root, env, executable, desktop):
    project = root / 'project'
    project.mkdir()
    path = project / 'lines.txt'
    path.write_text(('a' + ' ' * 83 + 'b\n') * 2)
    config = Path(env['XDG_CONFIG_HOME']) / 'wsap_editor' / 'settings.json'
    config.parent.mkdir(parents=True)
    config.write_text('''{"theme_name":"One Light","dark_mode":false,"ui_font_size":14,
        "buffer_font_size":14,"lsp_enabled":false,"show_welcome":false,
        "show_minimap":false,"vim_mode":false,"blink_cursor":false}''')
    log = root / 'editor.log'
    args = [executable, '--width', '1164', '--height', '710', '--dir', project, path]
    with log.open('wb') as output, running(args, env=env, cwd=project,
                                           stdout=output, stderr=output) as app:
        try:
            desktop.attach(app, log)
            check_menu(desktop)
            desktop.close()
            assert app.wait(timeout=8) == 0
        except Exception:
            print(log.read_text(errors='replace')[-2400:], file=sys.stderr)
            raise


class Wayland:
    def __init__(self, env, pointer, ipc):
        self.env = env
        self.pointer = pointer
        self.ipc = ipc

    def attach(self, app, log):
        self.log = log
        wait_for(lambda: app.poll() is not None or b'.attach(wl_buffer' in log.read_bytes(),
                 'the first editor buffer')
        assert app.poll() is None
        time.sleep(0.4)

    def click(self, x, y, prefix=''):
        for command in [f'{x} {y}', prefix + 'press', prefix + 'release']:
            self.pointer.stdin.write(command + '\n')
            self.pointer.stdin.flush()
            assert self.pointer.stdout.readline() == 'ok\n'

    def open_menu(self):
        self.click(450, 165, 'r')
        result = wait_for(lambda: re.search(rb'xdg_popup[@#](\d+)\.configure\(',
                                            self.log.read_bytes()), 'xdg_popup.configure')
        self.popup = rb'xdg_popup[@#]' + result[1]
        assert re.search(self.popup + rb'\.grab\(', self.log.read_bytes())

    def select_all(self):
        # Select All is the fourth row of the Wayland menu at scale 1.
        self.click(510, 263)
        wait_for(lambda: re.search(self.popup + rb'\.destroy\(', self.log.read_bytes()),
                 'the same xdg_popup to close')

    def sample(self):
        time.sleep(0.2)
        image = subprocess.check_output(['grim', '-t', 'ppm', '-'], env=self.env, timeout=5)
        magic, size, depth, rgb = image.split(b'\n', 3)
        assert (magic, size, depth) == (b'P6', b'1400 900', b'255')

        def pixel(x, y):
            offset = (y * 1400 + x) * 3
            return rgb[offset:offset + 3]
        return sample(pixel)

    def close(self):
        subprocess.run(['swaymsg', '-s', self.ipc, '[app_id="wsap_editor"] kill'],
                       env=self.env, check=True, timeout=5)


def wayland(root, env, executable, mode):
    tools = ['sway'] if mode == '--inline' else ['sway', 'swaymsg', 'grim']
    for tool in tools:
        if not shutil.which(tool):
            if mode == '--inline' and env.get('WSAP_TEST_LIVE_WINDOW') == '1':
                sys.exit(subprocess.call([executable], env=env))
            skip(f'{tool} is required for the private compositor')
    for name in ('WAYLAND_DISPLAY', 'WAYLAND_SOCKET', 'DISPLAY', 'SWAYSOCK',
                 'DBUS_SESSION_BUS_ADDRESS', 'XAUTHORITY'):
        env.pop(name, None)
    env.update(XDG_RUNTIME_DIR=str(root), XDG_SESSION_TYPE='wayland')
    config = root / 'sway.conf'
    config.write_text('output HEADLESS-1 mode --custom 1400x900@60Hz scale 1\n'
                      'default_border none\nxwayland disable\n')
    compositor = dict(env, WLR_BACKENDS='headless', WLR_RENDERER='pixman',
                      WLR_LIBINPUT_NO_DEVICES='1')
    with running(['sway', '--unsupported-gpu', '-c', config], env=compositor) as sway:
        def display():
            assert sway.poll() is None, 'Sway exited during startup'
            return next((p for p in root.glob('wayland-*') if p.is_socket()), None)
        env['WAYLAND_DISPLAY'] = wait_for(display, 'private Wayland socket').name
        if mode == '--inline':
            env['WSAP_TEST_LIVE_WINDOW'] = '1'
            sys.exit(subprocess.call([executable], env=env))
        ipc = wait_for(lambda: next(root.glob('sway-ipc.*.sock'), None), 'private Sway IPC')
        with running([mode, '1400', '900'], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, text=True, env=env) as pointer:
            assert pointer.stdout.readline() == 'ok\n'
            test_native(root, dict(env, WAYLAND_DEBUG='client'), executable,
                        Wayland(env, pointer, ipc))
            pointer.stdin.close()
            assert pointer.wait(timeout=3) == 0


def main():
    if not __debug__:
        raise RuntimeError('This test needs Python assertions enabled')
    executable = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix='popup-', dir=os.getenv('TMPDIR', os.getcwd())) as tmp:
        root = Path(tmp).resolve()
        env = dict(os.environ, WSAP_NO_SESSION='1', WSAP_RENDERER='cpu', TMPDIR=str(root))
        for name in ('HOME', 'USERPROFILE', 'XDG_CONFIG_HOME', 'XDG_STATE_HOME',
                     'XDG_CACHE_HOME', 'XDG_DATA_HOME', 'LOCALAPPDATA'):
            directory = root / name
            directory.mkdir()
            env[name] = str(directory)
        env['APPDATA'] = env['XDG_CONFIG_HOME']
        if sys.platform == 'win32':
            if env.get('WSAP_TEST_LIVE_WINDOW') != '1':
                skip('Set WSAP_TEST_LIVE_WINDOW=1 on an interactive Windows desktop')
            # Embeddable Python omits the script directory from its module path.
            sys.path.insert(0, str(Path(__file__).resolve().parent))
            from win32 import Windows
            test_native(root, env, executable, Windows(wait_for, sample))
        else:
            wayland(root, env, executable, sys.argv[2])


if __name__ == '__main__':
    main()
