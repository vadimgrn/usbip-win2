import argparse
import random
import subprocess
import sys
import time

usbip_path = r"C:\Program Files\USBip\usbip.exe"


def non_negative_int(value):
    try:
        parsed = int(value)
    except ValueError:
        raise argparse.ArgumentTypeError(f"invalid int value: {value!r}")
    if parsed < 0:
        raise argparse.ArgumentTypeError("value must be >= 0")
    return parsed


def run(args):
    subprocess.run(args, stderr=subprocess.STDOUT)


def loop(usbip, remote, busid, max_delay, count):
    stop = max_delay + 1
    for i in range(count):
        print(f"#{i + 1}")
        run([usbip, "attach", "--remote", remote, "--bus-id", busid])

        if stop > 1:
            sec = random.randrange(stop)
            if sec:
                time.sleep(sec)

        run([usbip, "detach", "--all"])


def parse_args():
    p = argparse.ArgumentParser(
        description="usbip attach/detach loop",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )

    p.add_argument(
        "-r", "--remote", type=str, dest="remote", metavar="HOST", required=True,
        help="usbip server address",
    )

    p.add_argument(
        "-b", "--bus-id", type=str, dest="busid", metavar="ID", required=True,
        help="bus ID of the USB device",
    )

    p.add_argument(
        "-d", "--max-delay", type=non_negative_int, default=3, dest="max_delay", metavar="SEC",
        help="maximum delay before detach, in seconds",
    )

    p.add_argument(
        "-p", "--program", type=str, default=usbip_path, dest="usbip", metavar="PATH",
        help="path to usbip.exe",
    )

    p.add_argument(
        "count", type=non_negative_int, default=0xFFFF, nargs="?", metavar="N",
        help="number of iterations",
    )

    return p.parse_args()


def main():
    try:
        args = parse_args()
        loop(args.usbip, args.remote, args.busid, args.max_delay, args.count)
    except KeyboardInterrupt:
        return 130
    except Exception as e:
        print(e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
