#!/usr/bin/env python3
"""One-window installer: plug in a board, pick the port, click a button."""
import io, os, sys, threading, tkinter as tk
from tkinter import ttk
import serial.tools.list_ports
import esptool

def res(name):
    base = getattr(sys, "_MEIPASS", os.path.dirname(os.path.abspath(__file__)))
    return os.path.join(base, name)

class Log(io.TextIOBase):
    def __init__(self, w): self.w = w
    def write(self, s):
        self.w.after(0, lambda: (self.w.insert("end", s), self.w.see("end")))
        return len(s)
    def flush(self): pass

root = tk.Tk()
root.title("T-HMI OS Installer")
root.geometry("560x420")
top = ttk.Frame(root, padding=10); top.pack(fill="x")
ttk.Label(top, text="Port:").pack(side="left")
port = ttk.Combobox(top, width=30); port.pack(side="left", padx=6)
def refresh():
    ports = [p.device for p in serial.tools.list_ports.comports()]
    port["values"] = ports
    if ports and not port.get(): port.set(ports[0])
ttk.Button(top, text="Refresh", command=refresh).pack(side="left")
log = tk.Text(root, height=16, font=("monospace", 9)); log.pack(fill="both", expand=True, padx=10, pady=6)
btns = ttk.Frame(root, padding=10); btns.pack(fill="x")

def flash(chip, binfile, offset):
    p = port.get()
    if not p:
        log.insert("end", "No port selected. Plug the board in and press Refresh.\n"); return
    for b in (b1, b2): b.state(["disabled"])
    def run():
        old = sys.stdout, sys.stderr
        sys.stdout = sys.stderr = Log(log)
        try:
            esptool.main(["--chip", chip, "--port", p, "--baud", "460800", "write_flash", offset, res(binfile)])
            print("\nDone! The board restarts by itself.\n")
        except PermissionError:
            print("\nNo permission for the port. Add yourself to the 'uucp' (Arch) or 'dialout' group, then log out and in.\n")
        except SystemExit:
            print("\nFlash stopped. If it can't connect, hold BOOT while plugging in USB and try again.\n")
        except Exception as e:
            print(f"\nError: {e}\nIf it can't connect, hold BOOT while plugging in USB and try again.\n")
        finally:
            sys.stdout, sys.stderr = old
            root.after(0, lambda: [b.state(["!disabled"]) for b in (b1, b2)])
    threading.Thread(target=run, daemon=True).start()

b1 = ttk.Button(btns, text="Install T-HMI OS", command=lambda: flash("esp32s3", "thmi-os.bin", "0x0"))
b2 = ttk.Button(btns, text="Install Bluetooth bridge (ESP32 board)", command=lambda: flash("esp32", "btbridge.bin", "0x1000"))
b1.pack(side="left", padx=4); b2.pack(side="left", padx=4)
refresh()
root.mainloop()
