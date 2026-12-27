"""Title and text of a message box that a runtime's game shows, if any: python box.py <part of the game's path>"""
import ctypes, sys
from ctypes import wintypes as w
u, k = ctypes.WinDLL('user32'), ctypes.WinDLL('kernel32')
k.OpenProcess.restype = w.HANDLE
k.QueryFullProcessImageNameW.argtypes = [w.HANDLE, w.DWORD, w.LPWSTR, ctypes.POINTER(w.DWORD)]
k.CloseHandle.argtypes = [w.HANDLE]
PROC = ctypes.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)

def text(window, get):
    out = ctypes.create_unicode_buffer(2000)
    get(window, out, 2000)
    return ' '.join(out.value.split())

def game(window):
    pid = w.DWORD()
    u.GetWindowThreadProcessId(window, ctypes.byref(pid))
    process = k.OpenProcess(0x1000, False, pid)
    if not process: return False
    name, size = ctypes.create_unicode_buffer(1000), w.DWORD(1000)
    k.QueryFullProcessImageNameW(process, 0, name, ctypes.byref(size))
    k.CloseHandle(process)
    return sys.argv[1].lower() in name.value.lower() and name.value.lower().endswith('skyrimse.exe')

def each(window, _):
    if text(window, u.GetClassNameW) == '#32770' and u.IsWindowVisible(window) and game(window):
        parts = []
        inner = PROC(lambda child, _: parts.append(text(child, u.GetWindowTextW)) or True)
        u.EnumChildWindows(window, inner, 0)
        print(text(window, u.GetWindowTextW), '|', ' '.join(p for p in parts if p)[:600])
    return True

sys.stdout.reconfigure(encoding='utf-8')
u.EnumWindows(PROC(each), 0)
