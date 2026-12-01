"""Windows Explorer context-menu & .prism file-association helper (HKCU, no admin required)."""

import ctypes
import os
import sys


def get_launch_command() -> str:
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    gui_py = os.path.join(root, "prism_gui.py")
    py_exe = sys.executable
    if py_exe.lower().endswith("python.exe"):
        pyw = py_exe[:-10] + "pythonw.exe"
        if os.path.exists(pyw):
            py_exe = pyw
    return f'"{py_exe}" "{gui_py}"'


def _notify_shell_assoc_changed() -> None:
    if sys.platform != "win32":
        return
    try:
        ctypes.windll.shell32.SHChangeNotify(0x08000000, 0x0000, None, None)
    except Exception:
        pass


def is_prism_associated() -> bool:
    if sys.platform != "win32":
        return False
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Classes\.prism") as k:
            val, _ = winreg.QueryValueEx(k, "")
            if val != "PRISMStudio.Archive":
                return False
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Classes\PRISMStudio.Archive\shell\open\command"):
            return True
    except OSError:
        return False


def is_registered() -> bool:
    if sys.platform != "win32":
        return False
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Classes\*\shell\PRISMCompress\command"):
            return is_prism_associated()
    except OSError:
        return False


def register_prism_association() -> dict:
    if sys.platform != "win32":
        return {"ok": False, "error": "Windows only"}
    try:
        import winreg
        cmd = get_launch_command()
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        prism_exe = os.path.join(root, "prism.exe")
        open_cmd = f'{cmd} "%1"'

        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, r"Software\Classes\.prism") as k:
            winreg.SetValueEx(k, "", 0, winreg.REG_SZ, "PRISMStudio.Archive")
            winreg.SetValueEx(k, "Content Type", 0, winreg.REG_SZ, "application/x-prism-archive")
        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, r"Software\Classes\.prism\OpenWithProgids") as k:
            winreg.SetValueEx(k, "PRISMStudio.Archive", 0, winreg.REG_NONE, b"")

        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, r"Software\Classes\PRISMStudio.Archive") as k:
            winreg.SetValueEx(k, "", 0, winreg.REG_SZ, "PRISM Compressed Archive")
            winreg.SetValueEx(k, "FriendlyTypeName", 0, winreg.REG_SZ, "PRISM Compressed Archive")
        if os.path.exists(prism_exe):
            with winreg.CreateKey(winreg.HKEY_CURRENT_USER, r"Software\Classes\PRISMStudio.Archive\DefaultIcon") as k:
                winreg.SetValueEx(k, "", 0, winreg.REG_SZ, f'"{prism_exe}",0')
        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, r"Software\Classes\PRISMStudio.Archive\shell\open") as k:
            winreg.SetValueEx(k, "", 0, winreg.REG_SZ, "Open in PRISM Studio")
        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, r"Software\Classes\PRISMStudio.Archive\shell\open\command") as k:
            winreg.SetValueEx(k, "", 0, winreg.REG_SZ, open_cmd)

        _notify_shell_assoc_changed()
        return {"ok": True, "associated": True, "command": open_cmd}
    except Exception as e:
        return {"ok": False, "error": str(e)}


def unregister_prism_association() -> dict:
    if sys.platform != "win32":
        return {"ok": False, "error": "Windows only"}
    try:
        import winreg
        for key_path in (
            r"Software\Classes\.prism\OpenWithProgids",
            r"Software\Classes\.prism",
            r"Software\Classes\PRISMStudio.Archive\DefaultIcon",
            r"Software\Classes\PRISMStudio.Archive\shell\open\command",
            r"Software\Classes\PRISMStudio.Archive\shell\open",
            r"Software\Classes\PRISMStudio.Archive\shell",
            r"Software\Classes\PRISMStudio.Archive",
        ):
            try:
                winreg.DeleteKey(winreg.HKEY_CURRENT_USER, key_path)
            except OSError:
                pass
        _notify_shell_assoc_changed()
        return {"ok": True, "associated": False}
    except Exception as e:
        return {"ok": False, "error": str(e)}


def register_shell_integration() -> dict:
    if sys.platform != "win32":
        return {"ok": False, "error": "Windows only"}
    try:
        import winreg
        assoc = register_prism_association()
        if not assoc.get("ok"):
            return assoc
        cmd = get_launch_command()
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        prism_exe = os.path.join(root, "prism.exe")

        # Explorer context menu on files & folders: "Compress with PRISM"
        for base in (r"Software\Classes\*\shell\PRISMCompress", r"Software\Classes\Directory\shell\PRISMCompress"):
            with winreg.CreateKey(winreg.HKEY_CURRENT_USER, base) as k:
                winreg.SetValueEx(k, "", 0, winreg.REG_SZ, "Compress with PRISM")
                if os.path.exists(prism_exe):
                    winreg.SetValueEx(k, "Icon", 0, winreg.REG_SZ, f'"{prism_exe}",0')
            with winreg.CreateKey(winreg.HKEY_CURRENT_USER, base + r"\command") as k:
                winreg.SetValueEx(k, "", 0, winreg.REG_SZ, f'{cmd} --pack "%1"')

        _notify_shell_assoc_changed()
        return {"ok": True, "registered": True, "associated": True}
    except Exception as e:
        return {"ok": False, "error": str(e)}


def unregister_shell_integration() -> dict:
    if sys.platform != "win32":
        return {"ok": False, "error": "Windows only"}
    try:
        import winreg
        unregister_prism_association()
        for key_path in (
            r"Software\Classes\*\shell\PRISMCompress\command",
            r"Software\Classes\*\shell\PRISMCompress",
            r"Software\Classes\Directory\shell\PRISMCompress\command",
            r"Software\Classes\Directory\shell\PRISMCompress",
        ):
            try:
                winreg.DeleteKey(winreg.HKEY_CURRENT_USER, key_path)
            except OSError:
                pass
        _notify_shell_assoc_changed()
        return {"ok": True, "registered": False, "associated": False}
    except Exception as e:
        return {"ok": False, "error": str(e)}
