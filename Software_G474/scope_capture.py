#!/usr/bin/env python3
"""
Non-intrusive 10 kHz on-chip RAM waveform capture via J-Link SWD (no CPU halt).
Usage:
  python scope_capture.py [rising|falling|now] [trig_level_A]
"""
import os
import struct
import subprocess
import sys
import tempfile

ELF = r"C:\Projects\Buck_Boost\Software_G474\build\Debug\Buck_Boost_Power_SupplyVer1.1.elf"
NM = r"G:\Environment\Arm_GNU\arm-gnu-toolchain-15.2.rel1-mingw-w64-i686-arm-none-eabi\bin\arm-none-eabi-nm.exe"
JLINK = r"G:\Environment\JLink_V956\JLink.exe"
SCOPE_LEN = 1024
SCOPE_PRE_PTS = 200
TS_MS = 0.1  # 10 kHz

def get_addrs():
    out = subprocess.check_output([NM, "-n", ELF]).decode()
    want = {
        "scope_ch0", "scope_ch1", "scope_ch2", "scope_ch3",
        "scope_trig_level", "scope_trig_dir", "scope_arm", "scope_done",
        "scope_trig_idx", "scope_state",
    }
    addrs = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] in want:
            addrs[parts[2]] = int(parts[0], 16)
    return addrs

def run_jlink(cmds):
    fd, scr = tempfile.mkstemp(suffix=".jlink")
    os.close(fd)
    with open(scr, "w", encoding="ascii") as fp:
        fp.write("\n".join(["si SWD", "speed 4000", "connect"] + cmds + ["exit"]) + "\n")
    try:
        out = subprocess.check_output(
            [JLINK, "-Device", "STM32G474RE", "-If", "SWD", "-Speed", "4000",
             "-AutoConnect", "1", "-ExitOnError", "1", "-CommandFile", scr]
        ).decode(errors="ignore")
    finally:
        os.remove(scr)
    return out

def main():
    mode = sys.argv[1].lower() if len(sys.argv) > 1 else "rising"
    level = float(sys.argv[2]) if len(sys.argv) > 2 else 0.7
    suffix = ("_" + sys.argv[3]) if len(sys.argv) > 3 else ""
    dir_val = {"falling": 0, "rising": 1, "now": 2}.get(mode, 1)
    level_u32 = struct.unpack("<I", struct.pack("<f", level))[0]
    a = get_addrs()

    # 1. Configure trigger and arm (CPU keeps running!)
    run_jlink([
        f"w4 0x{a['scope_trig_level']:08X} 0x{level_u32:08X}",
        f"w1 0x{a['scope_trig_dir']:08X} {dir_val}",
        f"w1 0x{a['scope_done']:08X} 0",
        f"w1 0x{a['scope_arm']:08X} 1",
    ])

    # 2. Poll until scope_done == 1
    done = 0
    for _ in range(30):
        out = run_jlink(["sleep 150", f"mem8 0x{a['scope_done']:08X} 1", f"mem32 0x{a['scope_trig_idx']:08X} 1"])
        for line in out.splitlines():
            if f"{a['scope_done']:08X} =" in line:
                done = int(line.split("=")[1].strip().split()[0], 16)
            if f"{a['scope_trig_idx']:08X} =" in line:
                trig_idx = int(line.split("=")[1].strip().split()[0], 16)
        if done:
            break
    if not done:
        print("ERROR: Trigger timeout (is load step crossing the trigger level?)")
        sys.exit(2)

    # 3. Dump all 4 channels (16 KB total) to temp binaries
    tmp = tempfile.gettempdir()
    bins = [os.path.join(tmp, f"scope_ch{i}.bin") for i in range(4)]
    cmds = [f'savebin {bins[i]} 0x{a[f"scope_ch{i}"]:08X} 0x{SCOPE_LEN * 4:X}' for i in range(4)]
    run_jlink(cmds)

    chs = []
    for p in bins:
        with open(p, "rb") as fp:
            raw = fp.read()
        os.remove(p)
        chs.append(list(struct.unpack(f"<{SCOPE_LEN}f", raw)))

    n_pts = SCOPE_LEN if mode != "now" else (SCOPE_LEN - SCOPE_PRE_PTS)
    start = ((trig_idx + SCOPE_LEN - SCOPE_PRE_PTS) % SCOPE_LEN) if mode != "now" else 0
    t0 = -SCOPE_PRE_PTS * TS_MS if mode != "now" else 0.0

    def unwrap(arr):
        return [arr[(start + i) % SCOPE_LEN] for i in range(n_pts)]

    vout, iout, il, ti = [unwrap(c) for c in chs]

    csv_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), f"scope_{mode}{suffix}.csv")
    with open(csv_path, "w", encoding="utf-8") as fp:
        fp.write("t_ms,vout_raw,iout,il,target_il\n")
        for i in range(n_pts):
            fp.write(f"{t0 + i * TS_MS:.2f},{vout[i]:.5f},{iout[i]:.5f},{il[i]:.5f},{ti[i]:.5f}\n")

    v_pre = sum(vout[:min(150, n_pts)]) / min(150, n_pts)
    v_end = sum(vout[-150:]) / 150
    v_min, v_max = min(vout), max(vout)
    i_min_t = (vout.index(v_min)) * TS_MS + t0
    i_max_t = (vout.index(v_max)) * TS_MS + t0

    print(f"Captured mode={mode}, level={level}A, pts={n_pts}, saved={csv_path}")
    print(f"  Vout pre  avg : {v_pre:.4f} V")
    print(f"  Vout post avg : {v_end:.4f} V")
    print(f"  Vout min      : {v_min:.4f} V  @ t={i_min_t:+.2f} ms  (dv={v_min - v_end:+.4f} V)")
    print(f"  Vout max      : {v_max:.4f} V  @ t={i_max_t:+.2f} ms  (dv={v_max - v_end:+.4f} V)")
    print(f"  Vout pk-pk    : {v_max - v_min:.4f} V")
    print(f"  Iout range    : {min(iout):.3f} A .. {max(iout):.3f} A")
    print(f"  IL   range    : {min(il):.3f} A .. {max(il):.3f} A")
    print("  --- Around t=0ms (-2ms .. +10ms, step 0.5ms) ---")
    for i in range(n_pts):
        t = t0 + i * TS_MS
        if -2.0 <= t <= 10.0 and (i % 5 == 0):
            print(f"  t={t:+6.2f}ms: Vout={vout[i]:7.3f}V  Iout={iout[i]:5.2f}A  IL={il[i]:5.2f}A  ti={ti[i]:5.2f}A")

if __name__ == "__main__":
    main()
