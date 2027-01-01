"""Exercise the actual layered popup on an interactive Windows desktop at 96 DPI."""

import ctypes as c
from ctypes import wintypes as w
import time

user = c.WinDLL('user32', use_last_error=True)
gdi = c.WinDLL('gdi32', use_last_error=True)
user.GetForegroundWindow.restype = w.HWND
user.WindowFromPoint.restype = w.HWND
user.WindowFromPoint.argtypes = [w.POINT]
user.GetDC.restype = w.HDC
user.ReleaseDC.argtypes = [w.HWND, w.HDC]
user.PostMessageW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
gdi.CreateCompatibleDC.argtypes = [w.HDC]
gdi.CreateCompatibleDC.restype = w.HDC
gdi.CreateCompatibleBitmap.argtypes = [w.HDC, c.c_int, c.c_int]
gdi.CreateCompatibleBitmap.restype = w.HBITMAP
gdi.SelectObject.argtypes = [w.HDC, w.HANDLE]
gdi.SelectObject.restype = w.HANDLE
gdi.DeleteObject.argtypes = [w.HANDLE]
gdi.DeleteDC.argtypes = [w.HDC]
gdi.BitBlt.argtypes = [w.HDC, c.c_int, c.c_int, c.c_int, c.c_int, w.HDC, c.c_int, c.c_int, w.DWORD]
gdi.GetPixel.argtypes = [w.HDC, c.c_int, c.c_int]
gdi.GetPixel.restype = w.DWORD
user.SetProcessDPIAware()


class Windows:
    def __init__(self, wait_for, sample):
        self.wait_for = wait_for
        self.sample_at = sample

    def windows(self):
        handles = []

        @c.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
        def visit(hwnd, unused):
            owner = w.DWORD()
            user.GetWindowThreadProcessId(hwnd, c.byref(owner))
            if owner.value == self.app.pid and user.IsWindowVisible(hwnd):
                handles.append(hwnd)
            return True

        assert user.EnumWindows(visit, 0)
        assert self.app.poll() is None
        return handles

    def attach(self, app, log):
        self.app = app
        self.main, = self.wait_for(self.windows, 'editor window')
        user.SetForegroundWindow(self.main)
        self.wait_for(lambda: user.GetForegroundWindow() == self.main, 'editor focus')
        assert user.GetDpiForWindow(self.main) == 96, 'Use a 100% scale test desktop'
        time.sleep(1)

    def screen_point(self, x, y):
        pt = w.POINT(x, y)
        assert user.ClientToScreen(self.main, c.byref(pt))
        return pt

    def sample(self):
        time.sleep(0.3)
        assert user.GetForegroundWindow() == self.main
        origin = self.screen_point(0, 0)
        screen = user.GetDC(None)
        dc = gdi.CreateCompatibleDC(screen)
        bitmap = gdi.CreateCompatibleBitmap(screen, 560, 310)
        previous = gdi.SelectObject(dc, bitmap)
        assert screen and dc and bitmap and previous

        def pixel(x, y):
            color = gdi.GetPixel(dc, x, y)
            assert color != 0xffffffff
            return color & 255, color >> 8 & 255, color >> 16 & 255

        try:
            # Include layered windows and take all samples from one compositor frame.
            assert gdi.BitBlt(dc, 0, 0, 560, 310, screen, origin.x, origin.y, 0x40CC0020)
            return self.sample_at(pixel)
        finally:
            gdi.SelectObject(dc, previous)
            gdi.DeleteObject(bitmap)
            gdi.DeleteDC(dc)
            user.ReleaseDC(None, screen)

    def click(self, window, x, y, right=False):
        assert window in self.windows()
        pt = self.screen_point(x, y)
        assert user.WindowFromPoint(pt) == window, 'Expected clickable menu content'
        assert user.ScreenToClient(window, c.byref(pt))
        position = pt.y << 16 | pt.x
        down, up, button = (0x204, 0x205, 2) if right else (0x201, 0x202, 1)
        for msg, state in ((0x200, 0), (down, button), (up, 0)):
            assert user.PostMessageW(window, msg, state, position)

    def open_menu(self):
        self.click(self.main, 450, 165, right=True)
        popup, = self.wait_for(lambda: set(self.windows()) - {self.main}, 'native menu')
        assert user.GetWindowLongW(popup, -20) & 0x80000, 'Expected WS_EX_LAYERED'
        self.popup = popup

    def select_all(self):
        # At 96 DPI the fourth row ends just before the divider at y = 264.
        self.click(self.popup, 510, 249)
        self.wait_for(lambda: self.windows() == [self.main], 'popup dismissal')

    def close(self):
        assert user.PostMessageW(self.main, 0x10, 0, 0)
