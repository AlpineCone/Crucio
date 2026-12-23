#!/usr/bin/env python3
"""Runs programs through `crucio debug-adapter`, as an editor does.

usage: debugger.py <crucio>
"""

import json
import os
import queue
import shutil
import subprocess
import sys
import tempfile
import threading

FOLDER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "debugger")
COMPILER = os.path.abspath(sys.argv[1])
PATIENCE = 120
failures = 0


def check(what, found, wanted):
    global failures
    if found != wanted:
        failures += 1
        print(f"{what}\n  found:  {found!r}\n  wanted: {wanted!r}")


class Session:
    """A program that is controlled by the debugger."""

    def __init__(self, program, breakpoints=(), **options):
        self.path = os.path.join(FOLDER, program)
        self.process = subprocess.Popen([COMPILER, "debug-adapter"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.messages = queue.Queue()
        self.number = 0
        self.output = ""
        self.exit_code = None
        self.reply = {}
        threading.Thread(target=self.listen, daemon=True).start()
        self.ask("initialize", adapterID="crucio")
        self.launched = self.ask("launch", program=self.path, **options)
        if self.launched:
            self.wait("initialized")
            self.set_breakpoints(breakpoints)
            self.ask("configurationDone")

    def listen(self):
        stream = self.process.stdout
        while True:
            length = 0
            while line := stream.readline().strip():
                length = int(line.split(b":")[1])
            if length == 0:
                break
            self.messages.put(json.loads(stream.read(length)))
        self.messages.put(None)

    def next(self):
        message = self.messages.get(timeout=PATIENCE)
        if message is None:
            sys.exit("the debugger ended too early")
        if message.get("event") == "output":
            self.output += message["body"]["output"]
        elif message.get("event") == "exited":
            self.exit_code = message["body"]["exitCode"]
        return message

    def ask(self, command, **arguments):
        self.number += 1
        text = json.dumps({"seq": self.number, "type": "request", "command": command, "arguments": arguments}).encode()
        self.process.stdin.write(b"Content-Length: %d\r\n\r\n" % len(text) + text)
        self.process.stdin.flush()
        while True:
            self.reply = self.next()
            if self.reply["type"] == "response" and self.reply["request_seq"] == self.number:
                return self.reply["success"]

    def wait(self, *events):
        while True:
            message = self.next()
            if message.get("event") in events:
                return message

    def set_breakpoints(self, breakpoints, path=None):
        """A number, or a dictionary with a line and more."""
        lines = [one if isinstance(one, dict) else {"line": one} for one in breakpoints]
        self.ask("setBreakpoints", source={"path": path or self.path}, breakpoints=lines)
        return self.reply["body"]["breakpoints"]

    def stop(self):
        """Waits, and says why and where the program stopped."""
        message = self.wait("stopped", "terminated")
        if message["event"] == "terminated":
            return "ended"
        self.stopped = message["body"]
        self.ask("stackTrace", threadId=self.stopped["threadId"])
        self.frames = self.reply["body"]["stackFrames"]
        return " ".join([self.stopped["reason"], self.frames[0]["name"], str(self.frames[0]["line"])]) if self.frames else self.stopped["reason"]

    def go(self, command):
        self.ask(command, threadId=self.stopped["threadId"])
        return self.stop()

    def parts(self, reference):
        self.ask("variables", variablesReference=reference)
        return {one["name"]: one for one in self.reply["body"]["variables"]}

    def variables(self, frame=0, scope=0):
        self.ask("scopes", frameId=self.frames[frame]["id"])
        self.reference = self.reply["body"]["scopes"][scope]["variablesReference"]
        return self.parts(self.reference)

    def values(self, frame=0, scope=0):
        return {name: one["value"] for name, one in self.variables(frame, scope).items()}

    def evaluate(self, expression, frame=0):
        isGood = self.ask("evaluate", expression=expression, frameId=self.frames[frame]["id"])
        return self.reply["body"]["result"] if isGood else "error: " + self.reply["message"]

    def close(self):
        self.ask("disconnect")
        self.process.stdin.close()
        check("the exit code of the debugger", self.process.wait(PATIENCE), 0)


def test_values():
    session = Session("values.cru", [71])
    check("stop at a breakpoint", session.stop(), "breakpoint main 71")
    values = session.values()
    address = values.pop("pointer")
    check("a pointer", address.split(" at 0x")[0], "{x = 1, y = 2}")
    check("all variables", values, {
        "whole": "-42", "real": "2.5", "letter": "'é'", "isGood": "true", "text": '"say \\"hi\\"\\n"', "color": ".Green",
        "shape": ".Box(3, 4)", "point": "{x = 1, y = 2}", "nothing": "null", "something": "7", "row": "[10, 20, 30]",
        "list": "[1, 2]", "ages": '{"Ada": 36}', "total": "20"})
    check("the globals", session.values(scope=1), {"counter": "5"})
    variables = session.variables()
    opened = {name: {key: part["value"] for key, part in session.parts(variables[name]["variablesReference"]).items()}
              for name in ["shape", "point", "pointer", "row", "list", "ages"]}
    check("the parts", opened, {
        "shape": {"width": "3", "height": "4"}, "point": {"x": "1", "y": "2"}, "pointer": {"x": "1", "y": "2"},
        "row": {"[0]": "10", "[1]": "20", "[2]": "30"}, "list": {"[0]": "1", "[1]": "2"}, "ages": {'["Ada"]': "36"}})
    for expression, wanted in {
        "total + 1": "21", "point.x + point.y * 2": "5", "row[1]": "20", "shape == .Empty": "false", "color == .Green": "true",
        'text == "a"': "false", "nothing == null": "true", "something == 7": "true", "list[1]": "2", "list.count()": "2",
        "ages.isEmpty()": "false", "row.length": "3", "pointer.y": "2", "*pointer": "{x = 1, y = 2}", "whole < 0 && isGood": "true",
        "cast<float64>(whole) / 4.0": "-10.5", "0x10 + 1": "17", "counter * 2": "10", "-whole": "42", "color": ".Green",
        "twice(3)": "error: the debugger cannot call functions", "nope": "error: there is no variable 'nope' here",
        "row[3]": "error: the position is outside of the 3 elements", "1 +": "error: this is no expression",
        "point.z": "error: 'Point' has no field 'z'", "total / 0": "error: this divides by zero"}.items():
        check(expression, session.evaluate(expression), wanted)

    session.variables()
    changes = {"whole": "1 + 2", "real": "3", "letter": "'x'", "isGood": "!isGood", "color": ".Red", "nothing": "5", "something": "null", "total": "whole"}
    for name, value in changes.items():
        check(f"change '{name}'", session.ask("setVariable", variablesReference=session.reference, name=name, value=value), True)
    values = session.values()
    check("the changed variables", [values[name] for name in changes], ["3", "3.0", "'x'", "false", ".Red", "5", "null", "3"])
    session.variables()
    for name, value in {"whole": "2.5", "point": "1", "isGood": "1", "whole ": "1"}.items():
        check(f"a wrong change of '{name}'", session.ask("setVariable", variablesReference=session.reference, name=name, value=value), False)
    check("the wrong changes did nothing", session.values()["whole"], "3")

    for command, wanted in [("stepIn", "step Point.sum 24"), ("stepIn", "step main 72"), ("next", "step main 77")]:
        check(command, session.go(command), wanted)
    check("the end", session.go("continue"), "ended")
    check("the output", (session.output, session.exit_code), ("12\n6 24 5 3\n", 0))
    session.close()


def test_steps():
    session = Session("values.cru", [81], stopOnEntry=True)
    check("the first statement", session.stop(), "entry main 47")
    check("no variables yet", session.values(), {})
    check("a step", session.go("next"), "step main 48")
    check("one variable", session.values(), {"whole": "-42"})
    session.set_breakpoints([69])
    check("the first round", session.go("continue"), "breakpoint main 69")
    check("the variable of the loop", (session.evaluate("i"), session.evaluate("total")), ("0", "0"))
    check("into a call", session.go("stepIn"), "step twice 32")
    check("the calls", [(one["name"], one["line"]) for one in session.frames], [("twice", 32), ("main", 69)])
    check("a variable of the caller", session.evaluate("i + total", 1), "0")
    check("the variables of a call", session.values(), {"number": "0"})
    check("a statement on", session.go("next"), "step twice 33")
    check("back to the caller", session.go("stepOut"), "breakpoint main 69")
    session.set_breakpoints([42])
    check("inside of a recursion", [session.go("continue") for _ in range(3)], ["breakpoint factorial 42"] * 3)
    check("all calls", [one["name"] for one in session.frames], ["factorial"] * 3 + ["main"])
    check("the same variable in each", [session.values(i)["n"] for i in range(3)], ["2", "3", "4"])
    check("over the rest of a recursion", session.go("next"), "step main 64")
    check("to the end of a function", [session.go("next") for _ in range(2)], ["step main 60", "step main 82"])
    check("the end", session.go("stepOut"), "ended")
    session.close()


def test_breakpoints():
    session = Session("control.cru", [
        {"line": 25, "logMessage": "{item} of {items.length} is larger"}, 13, {"line": 53, "condition": "i == 41"},
        {"line": 37, "hitCondition": "2"}])
    check("generic code, for each type", (session.stop(), session.evaluate("a")), ("breakpoint larger 13", "2.5"))
    check("the messages", session.output, "5 of 4 is larger\n9 of 4 is larger\n")
    check("a condition", (session.go("continue"), session.evaluate("i")), ("breakpoint main 53", "41"))
    check("over the end of a loop", (session.go("next"), session.go("next")), ("step main 51", "step main 53"))
    check("after some hits", (session.go("continue"), session.evaluate("n")), ("breakpoint depthOf 37", "2"))
    session.set_breakpoints([62])
    session.ask("continue", threadId=1)
    session.ask("crucio/input", text="one\n")
    check("after input", session.stop(), "breakpoint main 62")
    check("a text that grows", [session.evaluate(one) for one in ["line", 'line.text() == "one"', "line.length()"]], ['"one"', "true", "3"])
    session.ask("continue", threadId=1)
    session.ask("crucio/input", text="two\n", isLast=True)
    session.stop()
    check("the end", session.go("continue"), "ended")
    check("the output", session.output.splitlines()[-3:], ["2 8 2.5 100 true 3", "you wrote one", "you wrote two"])
    session.close()

    session = Session("control.cru", [46])
    check("in an inline function", session.stop(), "breakpoint inline function 46")
    check("what it captures", {name: session.evaluate(name) for name in ["item", "limit"]}, {"item": "5", "limit": "4"})
    check("who called it", [one["name"] for one in session.frames], ["inline function", "countWhere", "main"])
    session.close()

    session = Session("control.cru", [{"line": 53, "condition": "i"}])
    session.stop()
    check("a condition that is none", session.output, "The condition 'i' could not be checked: it is no bool\n")
    session.close()


def test_mistakes():
    session = Session("mistake.cru")
    check("a failed check", session.stop(), "exception pick 5")
    check("what is wrong", session.stopped["text"], "index is out of range")
    check("why", (session.evaluate("position"), session.evaluate("items")), ("7", "[1, 2, 3]"))
    check("the end", session.go("continue"), "ended")
    check("the message", "mistake.cru:5:18: trap: index is out of range" in session.output, True)
    session.close()

    session = Session("crash.cru")
    check("a crash", session.stop(), "exception main 7")
    check("a pointer to nowhere", session.evaluate("nowhere"), "(not readable) at 0x10")
    check("the end", (session.go("continue"), session.exit_code != 0), ("ended", True))
    session.close()

    session = Session("missing.cru")
    check("a program with errors", (session.launched, session.reply["message"], "missing.cru" in session.output),
          (False, "the program could not be built", True))
    session.close()


def test_threads():
    session = Session("forever.cru", [10])
    session.stop()
    session.set_breakpoints([10, 14])
    reasons = ["breakpoint inline function 10"] + [session.go("continue") for _ in range(3)]
    check("a stop in each round", reasons, ["breakpoint inline function 10"] * 4)
    check("after the threads", session.go("continue"), "breakpoint main 14")
    session.set_breakpoints([])
    session.ask("continue", threadId=1)
    session.ask("pause", threadId=1)
    check("a pause", session.stop().rsplit(" ", 1)[0], "pause main")
    check("what all threads did", session.evaluate("visitors.value"), "6")
    session.variables()
    session.ask("setVariable", variablesReference=session.reference, name="isRunning", value="false")
    check("a changed variable ends the loop", session.go("continue"), "ended")
    session.close()

    session = Session("forever.cru")
    session.ask("terminate")
    check("a program that is stopped", session.stop(), "ended")
    session.close()


def test_project():
    with tempfile.TemporaryDirectory() as folder:
        project = shutil.copytree(os.path.join(FOLDER, "project"), os.path.join(folder, "project"))
        session = Session(project, args=["a", "b"], cwd=folder)
        session.close()
        session = Session(os.path.join(project, "project.cru"), args=["a", "b"], stopOnEntry=True)
        session.stop()
        settings = os.path.join(project, "source", "settings.cru")
        check("a breakpoint in another file", session.set_breakpoints([5], settings), [{"verified": True, "line": 5}])
        check("a stop there", session.go("continue"), "breakpoint half 5")
        check("its file", os.path.realpath(session.frames[0]["source"]["path"]), os.path.realpath(settings))
        check("a global", (session.evaluate("width"), session.evaluate("settings.width", 1)), ("650", "650"))
        check("the end", (session.go("continue"), session.exit_code, session.output), ("ended", 3, "326 2\n"))
        session.close()


for name, test in list(globals().items()):
    if name.startswith("test_"):
        test()
print(f"debugger: {failures} problems")
sys.exit(failures > 0)
