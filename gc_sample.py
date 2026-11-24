#!/usr/bin/env python3
"""Print GC samples from a running agenthost.

The host closes the agent-lisp memfd after spawn. The mapping stays in
/proc/<pid>/maps as /memfd:agent-lisp (deleted). This reads that mapping
through /proc/<pid>/mem. Run it as the user that owns agenthost.

  python3 gc_sample.py
  python3 gc_sample.py 27356
"""

import os
import struct
import sys


def host_pid(argv):
    if len(argv) > 2:
        sys.exit("usage: gc_sample.py [agenthost-pid]")
    if len(argv) == 2:
        return int(argv[1])
    out = os.popen("pgrep -n agenthost").read().strip()
    if not out:
        sys.exit("no agenthost process")
    return int(out)


def samples(pid):
    found = 0
    with open(f"/proc/{pid}/maps") as maps:
        lines = [line for line in maps if "agent-lisp" in line]
    if not lines:
        sys.exit(f"agenthost {pid} has no agent-lisp mapping")
    mem = os.open(f"/proc/{pid}/mem", os.O_RDONLY)
    try:
        for line in lines:
            start = int(line.split("-", 1)[0], 16)
            blob = os.pread(mem, 112, start)
            idx = struct.unpack_from("<I", blob, 8)[0]
            last, mx, count, _consed, tasks, _drops, _published, mail = struct.unpack_from(
                "<8Q", blob, 48
            )
            found += 1
            print(
                f"worker {idx}  last {last / 1e6:.3f} ms  max {mx / 1e6:.3f} ms  "
                f"collections {count}  thinks {tasks}  mailbox_full {mail}"
            )
    finally:
        os.close(mem)
    return found


def main():
    pid = host_pid(sys.argv)
    print(f"agenthost {pid}")
    try:
        samples(pid)
    except PermissionError:
        sys.exit(f"cannot read /proc/{pid}/mem")
    except OSError as err:
        sys.exit(f"cannot read agenthost {pid}: {err}")


if __name__ == "__main__":
    main()
