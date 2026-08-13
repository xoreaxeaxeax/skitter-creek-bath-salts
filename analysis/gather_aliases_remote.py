# Drive userspace/dram_alias on a remote target over SSH to collect alias
# pairs.  The remote target hangs periodically (DRAM controller
# reconfiguration destabilizes the system); recovery is via a Netbooter
# NP-05B switched PDU over HTTP.
#
# Algorithm and arg parsing are shared with gather_aliases.py; this module
# adds SSH transport and reboot/power-cycle recovery on top.

import argparse
import socket
from time import sleep

import paramiko
import requests

from gather_aliases import (
    DO_RESTORE,
    add_common_args,
    choose_initial_mask,
    derived_log_path,
    dram_alias_argv_tail,
    flips_for,
    make_run_log,
    MaskState,
    parse_dram_state_output,
    parse_installed_dimm_bytes,
    pick_pa,
    process_dram_alias_output,
    resolve_at_state,
    _size_label,
)

# ---- target machine ---------------------------------------------------------

DEFAULT_REMOTE_DIR = "~/skitter-creek-bath-salts/"

CONNECT_TIMEOUT = 15
EXEC_TIMEOUT    = 20
POWEROFF_DELAY  = 15
REBOOT_DELAY    = 90
REBOOT_EVERY    = 100

# ---- switched PDU (Netbooter NP-05B) ----------------------------------------

POWER_SWITCH   = 1  # 1-indexed
POWER_REBOOT_DELAY = 1  # seconds between off/on


def power_cycle(args):
    url_off = "http://%s:%s@%s:/cmd.cgi?$A3%%20%d%%200" % (
        args.pdu_user, args.pdu_password, args.pdu_host, POWER_SWITCH)
    url_on  = "http://%s:%s@%s:/cmd.cgi?$A3%%20%d%%201" % (
        args.pdu_user, args.pdu_password, args.pdu_host, POWER_SWITCH)
    requests.get(url_off)
    sleep(POWER_REBOOT_DELAY)
    requests.get(url_on)

# ---- main loop --------------------------------------------------------------

def parse_args():
    parser = argparse.ArgumentParser(
        description=(
            "Drive userspace/dram_alias on a remote SSH target to collect "
            "DRAM alias pairs, recovering hangs via a Netbooter NP-05B "
            "switched PDU."
        ),
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument(
        "host",
        help="hostname or IP of the remote target to SSH into (required)",
    )
    parser.add_argument(
        "-u", "--username",
        default=None,
        help="SSH username; if omitted, paramiko falls back to the local user",
    )
    parser.add_argument(
        "-p", "--password",
        default=None,
        help="SSH password; if omitted, key-based / agent auth is attempted",
    )
    parser.add_argument(
        "--remote-dir",
        default=DEFAULT_REMOTE_DIR,
        help="path to the repo root on the target",
    )
    parser.add_argument(
        "--pdu-host",
        default="switched_pdu",
        help="hostname or IP of the Netbooter NP-05B switched PDU",
    )
    parser.add_argument(
        "--pdu-user",
        default="admin",
        help="PDU web login username (lab default)",
    )
    parser.add_argument(
        "--pdu-password",
        default="admin",
        help="PDU web login password (lab default)",
    )
    add_common_args(parser)
    return parser.parse_args()


def probe_installed_dimm_bytes(client, remote_dir):
    _, stdout, _ = client.exec_command("sudo dmidecode --type 17", timeout=EXEC_TIMEOUT)
    return parse_installed_dimm_bytes(stdout)


def probe_fw_state(client, remote_dir):
    """SSH-equivalent of probe_fw_state_local from gather_aliases.

    Runs `sudo userspace/dram_state` on the remote target and parses its
    output for (fw_swizzle, fw_bankswap, fw_bank_addr_map).
    """
    cmd = "cd %s && sudo ./userspace/dram_state" % remote_dir
    _, stdout, _ = client.exec_command(cmd, timeout=EXEC_TIMEOUT)
    return parse_dram_state_output(stdout.read().decode())


def connect(client, args):
    # Pass username/password only if provided so paramiko falls back to its
    # defaults (local user, key/agent auth) when they are not.
    kwargs = {"timeout": CONNECT_TIMEOUT}
    if args.username is not None:
        kwargs["username"] = args.username
    if args.password is not None:
        kwargs["password"] = args.password
    client.connect(args.host, **kwargs)


def main():
    args = parse_args()
    run_log = make_run_log(args)

    client = paramiko.client.SSHClient()
    client.set_missing_host_key_policy(paramiko.AutoAddPolicy())

    max_address = None
    state = None
    fw_sw = fw_bk = fw_bam = None
    at_sw = at_bk = flip_sw = flip_bk = None

    while True:
        try:
            run_log.event("connect", host=args.host)
            connect(client, args)
        except paramiko.AuthenticationException as e:
            run_log.info("authentication failed for host %s (username=%s, password=%s): %s" % (
                args.host,
                args.username if args.username is not None else "<default>",
                "<provided>" if args.password is not None else "<none>",
                e,
            ))
            run_log.info("hint: pass --username and/or --password, or set up key-based auth")
            return 1
        except (paramiko.SSHException, socket.error) as e:
            run_log.event("connect_failed", error=str(e))
            run_log.event("power_cycle", reason="connect_failed")
            power_cycle(args)
            sleep(REBOOT_DELAY)
            continue

        if state is None:
            fw = probe_fw_state(client, args.remote_dir)
            if fw is None:
                run_log.info("failed to probe live MC state via remote dram_state; aborting")
                return 1
            fw_sw, fw_bk, fw_bam = fw
            at_sw, at_bk = resolve_at_state(args, fw)
            flip_sw, flip_bk = flips_for(fw_sw, fw_bk, at_sw, at_bk)

            dimms = probe_installed_dimm_bytes(client, args.remote_dir)
            if not dimms:
                run_log.info("failed to probe installed RAM via dmidecode (need sudo); aborting")
                return 1
            installed = sum(dimms)
            max_address, mask = choose_initial_mask(installed, args.mask_mode)
            state = MaskState(args.mask_mode, mask)

            if args.log == "<auto>":
                path = run_log.open_auto(dimms, fw_sw, fw_bk, at_sw, at_bk)
                run_log.event("log_opened", path=str(path))

            run_log.event("ram_probed",
                dimms=[_size_label(n) for n in sorted(dimms, reverse=True)],
                installed_bytes=installed,
                max_address="0x%x" % max_address,
                mask="0x%x" % state.mask,
                fw_swizzle=fw_sw,
                fw_bankswap=fw_bk,
                fw_bank_addr_map="0x%08x" % fw_bam,
                at_swizzle=at_sw,
                at_bankswap=at_bk)

        for _ in range(REBOOT_EVERY):
            if state.aliases_seen >= args.count:
                break

            pa = pick_pa(max_address)
            samples = state.samples
            tail = dram_alias_argv_tail(pa, state.mask, samples, flip_sw, flip_bk)
            cmd = "cd %s && sudo ./userspace/dram_alias %s" % (args.remote_dir, tail)

            try:
                _stdin, _stdout, _stderr = client.exec_command(cmd, timeout=EXEC_TIMEOUT)
                # decodes can timeout with PipeTimeout
                out = _stdout.read().decode()
                err = _stderr.read().decode()
            except (paramiko.SSHException, paramiko.buffered_pipe.PipeTimeout, socket.error, EOFError) as e:
                run_log.event("ssh_error", error=str(e) or type(e).__name__)
                break

            process_dram_alias_output(out, state, run_log,
                at_swizzle=at_sw,
                at_bankswap=at_bk,
                restore=DO_RESTORE,
                samples=samples,
                mask="0x%x" % state.mask)
            if err.strip():
                run_log.info(err.rstrip())

        if state.aliases_seen >= args.count:
            run_log.event("done", aliases_seen=state.aliases_seen)
            try:
                client.exec_command("sudo reboot", timeout=EXEC_TIMEOUT)
            except paramiko.SSHException:
                pass
            client.close()
            return 0

        # shut down cleanly if we can.  can't poweroff (bios won't come back up
        # that way), so try reboot to cleanly flush the filesystem, then power
        # cycle after it's had a chance.
        run_log.event("reboot")
        try:
            client.exec_command("sudo reboot", timeout=EXEC_TIMEOUT)
            sleep(POWEROFF_DELAY)
        except paramiko.SSHException:
            pass

        client.close()

        run_log.event("power_cycle")
        power_cycle(args)
        sleep(REBOOT_DELAY)


if __name__ == "__main__":
    raise SystemExit(main())
