"""Render site-specific configuration without copying secrets into the repository."""
import argparse
import grp
from pathlib import Path
import pwd
import re


def render(user, device, destination):
    account = pwd.getpwnam(user)
    group = grp.getgrgid(account.pw_gid).gr_name
    home = account.pw_dir
    if not (re.fullmatch(r"[a-z_][a-z0-9_-]*", user) and
            re.fullmatch(r"[a-z_][a-z0-9_-]*", group) and
            re.fullmatch(r"/home/[a-z_][a-z0-9_-]*", home) and
            re.fullmatch(r"/dev/serial/by-id/usb-FTDI_FT232R_[A-Za-z0-9_.-]+", device)
            and Path(device).is_char_device()):
        raise ValueError("Check service account and dedicated FT232R device path")
    destination.mkdir(exist_ok=True, mode=0o700)
    for name in ("bms-captures", "sniff-capture.service", "bms-mqtt-logger.service"):
        src = Path(__file__).with_name(name + ".in").read_text()
        out = src.replace("@USER@", user).replace("@GROUP@", group)
        (destination / name).write_text(out.replace("@HOME@", home).replace("@DEVICE@", device))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("user")
    parser.add_argument("device")
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    render(args.user, args.device, args.destination)
