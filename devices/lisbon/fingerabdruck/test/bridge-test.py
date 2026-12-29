#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""bridge-test.py: builds bridge-sim and checks how lisbon-fpc-bridge shares the sensor between libfprint and keyhold.
Runs on a PC, without a phone and without root."""
import os, random, socket, subprocess, sys, tempfile, time

here = os.path.dirname(os.path.abspath(__file__))
work = tempfile.mkdtemp()
TOKEN = "00" + "5a" * 68


class Client:
    def __init__(self, name="main"):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.s.connect(f"{work}/{name}")

    def say(self, text):
        self.s.send(text.encode())
        return self

    def hear(self, seconds=2):
        self.s.settimeout(seconds)
        try:
            return self.s.recv(1024).decode()
        except TimeoutError:
            return None

    def end(self):
        self.s.close()


def control(line):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(f"{work}/control")
    s.send(line.encode())
    return s.recv(256).decode().strip()


def until(what, seconds=2):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if control("state").startswith(what):
            return True
        time.sleep(.01)
    return False


failed = 0


def check(good, what):
    global failed
    failed += not good
    print("ok    " if good else "FAILED", what)


def enroll(main):
    main.say("ENROLL")
    until("enroll")
    for _ in range(3):
        control("stage")
    while not (answer := main.hear()).startswith(("OK", "ERR")):
        pass
    return answer


subprocess.run(["gcc", "-O2", "-g", "-fsanitize=address,undefined", "-Wall", "-Wextra", "-Wno-unused-function", "-pthread",
                f"{here}/bridge-sim.c", "-o", f"{work}/sim"], check=True)
sim = subprocess.Popen([f"{work}/sim", f"{work}/main", f"{work}/guest", f"{work}/control"],
                       stderr=open(f"{work}/log", "w"))
try:
    while not os.path.exists(f"{work}/guest") or not os.path.exists(f"{work}/control"):
        time.sleep(.01)
    main, state = Client(), Client("guest")
    check(main.say("HELLO").hear() == "OK 1 12", "libfprint finds the sensor")
    check(state.say("STATE").hear() == "OK 4242", "no finger")
    check(enroll(main) == "OK 1", "a finger is registered")
    check(state.say("STATE").hear() == "OK 4243 1", "keyhold sees it at once, with the new authenticator id")
    check(main.say("LIST").hear() == "OK 1", "the list for libfprint")

    touch = Client("guest").say("AUTH 77")
    check(until("auth 77"), "AUTH reaches the sensor with its challenge")
    control("miss")
    check([touch.hear(), touch.hear()] == ["TOUCH", "NOMATCH"], "a stranger")
    control(f"match 1 {TOKEN}")
    check([touch.hear(), touch.hear()] == ["TOUCH", "MATCH " + TOKEN], "a match brings the token, without a new AUTH")
    check(main.hear(.2) is None, "libfprint hears nothing of it")
    touch.end()

    main.say("IDENTIFY")
    check(until("auth 0"), "an unlock has no challenge")
    check(state.say("STATE").hear() == "OK 4243 1", "STATE while the lock screen waits for a finger")
    touch, begin = Client("guest").say("AUTH 78"), time.monotonic()
    check(touch.hear(4) == "END busy" and 1.5 < time.monotonic() - begin < 3.2, "AUTH gives up when the sensor stays taken")
    check(control("state").startswith("auth 0"), "and the unlock goes on")
    control(f"match 1 {TOKEN}")
    check([main.hear(), main.hear()] == ["ACQ 0", "OK 1"], "the unlock, no token for libfprint")
    touch.end()

    main.say("IDENTIFY")
    until("auth 0")
    touch = Client("guest").say("AUTH 79")
    time.sleep(.2)
    main.say("CANCEL")
    check(main.hear() == "ERR canceled" and until("auth 79"), "AUTH that waits gets the sensor when it is free")
    control("cancel 150")
    check(main.say("LIST").hear() == "OK 1", "libfprint interrupts AUTH")
    check(until("auth 79"), "AUTH goes on after a short interruption")
    main.say("IDENTIFY")
    check(until("auth 0"), "an unlock takes the sensor")
    check(touch.hear(4) == "END busy", "AUTH ends when it does not get it back")
    control("miss")
    check([main.hear(), main.hear()] == ["ACQ 0", "OK 0"] and until("idle"), "a stranger ends the unlock as before")
    touch.end()

    touch = Client("guest").say("AUTH 80")
    until("auth 80")
    touch.end()
    main.say("IDENTIFY")
    check(until("auth 0") and main.hear(.2) is None, "AUTH ends with its connection, the next request waits for that")
    main.say("CANCEL")
    main.hear()
    touch = Client("guest").say("AUTH 81")
    until("auth 81")
    main.say("IDENTIFY")
    main.say("CANCEL")
    check(main.hear() == "ERR canceled", "a request that did not begin yet can be cancelled")
    check(until("auth 81"), "and AUTH goes on")
    main.end()
    main = Client()
    check(control("state").startswith("auth 81"), "a client of libfprint that leaves does not end it")
    other = Client("guest").say("AUTH 82")
    check(other.hear(4) == "END busy", "only one AUTH at a time")
    other.end()

    control("die")
    check(touch.hear() == "END unavailable", "the HAL dies during AUTH")
    check(state.say("STATE").hear() == "ERR unavailable" and main.say("HELLO").hear() == "ERR unavailable", "nothing without a HAL")
    check(touch.say("AUTH 5").hear() == "END unavailable", "nor AUTH")
    control("register")
    time.sleep(.2)
    check(state.say("STATE").hear() == "OK 4243 1", "a new HAL")
    check(touch.say("AUTH 0").hear() == "END proto", "challenge 0 would be an unlock")
    check(enroll(main) == "OK 2" and state.say("STATE").hear() == "OK 4244 1 2", "a second finger")
    check(main.say("DELETE 1").hear() == "OK" and state.say("STATE").hear() == "OK 4244 2", "a finger is deleted")
    check(main.say("DELETE 0").hear() == "OK" and state.say("STATE").hear() == "OK 4244", "all of them")
    check(control("state") == "idle fingers=0 faults=0", "never two operations at a time in the HAL")
    touch.end()

    # everything at random moments: no answer may be missing, whatever crosses whatever
    enroll(main)
    rng, lost = random.Random(1), 0
    for i in range(400):
        control(f"cancel {rng.choice((0, 2, 20))}")
        touch = Client("guest").say(f"AUTH {i + 1000}")
        time.sleep(rng.choice((0, 0, .001, .01)))
        main.say(rng.choice(("IDENTIFY", "LIST")))
        time.sleep(rng.choice((0, 0, .001, .01)))
        if rng.random() < .3:
            touch.end()
        control(rng.choice(("miss", f"match 3 {TOKEN}", "state")))
        main.say("CANCEL")
        while (answer := main.hear(4)) and not answer.startswith(("OK", "ERR")):
            pass
        lost += answer is None
        touch.end()
    main.say("HELLO")
    while (answer := main.hear(4)) and not answer.startswith("OK 1 12"):
        pass
    check(not lost and answer, "400 random crossings, every request answered")
    check(until("idle") and control("state") == "idle fingers=1 faults=0", "and the HAL never saw two operations")
finally:
    sim.terminate()
    sim.wait()
if failed or "ERROR" in open(f"{work}/log").read():
    print(open(f"{work}/log").read())
subprocess.run(["rm", "-rf", work])
print(failed, "failed")
sys.exit(failed != 0)
