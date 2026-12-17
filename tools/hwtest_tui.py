"""Live view of a `./build.py hwtest --run`: the tests that are done, the one
that runs with every step and its result, the ones to come, and the overall
result. Plain curses, no extra packages.

`Report` turns the firmware's lines (HwTest/Src/main.c) into state, `frame()`
turns that into styled text, `run()` is the terminal and the serial port.
`python3 tests/hwtest_sim.py` shows it without a board."""

from __future__ import annotations

import locale
import os
import re
import sys
import textwrap
import time
from dataclasses import dataclass, field
from typing import Callable, Optional

START_RE = re.compile(r"HWTEST START:.*?test\(s\):((?: \w+)+)")
RESUME_RE = re.compile(r"HWTEST RESUME: test '(\w+)' hung")
RESULT_RE = re.compile(r"HWTEST RESULT: (PASS|FAIL|INCOMPLETE)\b")
HEAD_RE = re.compile(r"\[(\w+)\] (.*)")
END_RE = re.compile(r"(PASS|FAIL|SKIP) \((\d+) ms\)$")
SUMMARY_RE = re.compile(r"  (\w+) +(PASS|FAIL|SKIP|NOT RUN)( \([^)]*\))?(?:, passed up to (.+))?$")
LIVE_RE = re.compile(r"(adc|dac|LEDs): ")
WORDS_RE = re.compile(r"(\d+) good, (\d+) bad words")
STEPS = {"  ok    ": "ok", "  FAIL  ": "fail", "  skip  ": "skip", "  warn  ": "warn", "  ..    ": "doing", "  --    ": "info"}
SILENCE_S = 6.0  # nothing received for this long: say what to check
STUCK_S = 30.0  # the watchdog resets a hung board after about 14 s
LIVE_LINES = 3


@dataclass
class Step:
    kind: str  # ok | fail | skip | warn | doing | info | limit
    text: str
    start: float
    seconds: Optional[float] = None  # of a "doing" step, once something followed it
    stalled: bool = False            # the board hung during it


@dataclass
class Test:
    name: str
    what: str = ""
    state: str = "waiting"  # waiting | running | PASS | FAIL | SKIP
    steps: list[Step] = field(default_factory=list)
    start: float = 0.0
    seconds: Optional[float] = None
    top_clock: str = ""
    hung: bool = False
    good: int = 0  # memory words that read back right and wrong, all steps together
    bad: int = 0

    def add(self, kind: str, text: str, now: float) -> None:
        self.settle(now)
        words = WORDS_RE.search(text)
        if words:
            self.good += int(words.group(1))
            self.bad += int(words.group(2))
        self.steps.append(Step(kind, text, now))

    def settle(self, now: float) -> None:
        if self.steps and self.steps[-1].kind == "doing" and self.steps[-1].seconds is None:
            self.steps[-1].seconds = now - self.steps[-1].start

    def finish(self, state: str, now: float, seconds: Optional[float] = None) -> None:
        self.settle(now)
        self.state = state
        self.seconds = now - self.start if seconds is None else seconds


class Report:
    """State of one run, from the lines the board prints."""

    def __init__(self, names: list[str], now: float):
        self.tests = [Test(name) for name in names]
        self.begun = now         # this attempt, for the time without an answer
        self.started: Optional[float] = None
        self.ended: Optional[float] = None
        self.current: Optional[Test] = None
        self.verdict: Optional[str] = None
        self.warning = ""
        self.live: dict[str, str] = {}
        self.log: list[str] = []

    def find(self, name: str) -> Optional[Test]:
        return next((test for test in self.tests if test.name == name), None)

    def count(self, state: str) -> int:
        return sum(test.state == state for test in self.tests)

    def feed(self, line: str, now: float) -> None:
        begin = START_RE.search(line)
        if begin:
            self.__init__(begin.group(1).split(), self.begun)
            self.started = now
        elif self.started is None:
            return  # still the previous image
        if self.verdict is None:  # then only live values and the result, again and again
            self.log.append(line)
        if begin:
            return

        resume, result, head = RESUME_RE.search(line), RESULT_RE.search(line), HEAD_RE.match(line)
        if resume:
            test = self.find(resume.group(1))
            if test:
                if test.steps and test.steps[-1].kind == "doing":
                    test.steps[-1].stalled = True
                test.hung = True
                test.finish("FAIL", now)
                test.add("fail", "the test hung here and the watchdog reset the board", now)
                self.current = test  # its explanation follows
        elif result:
            if self.verdict is None:
                self.verdict, self.ended, self.current = result.group(1), now, None
        elif head and self.find(head.group(1)):
            test, end = self.find(head.group(1)), END_RE.match(head.group(2))
            if end:
                test.finish(end.group(1), now, int(end.group(2)) / 1000)
                self.current = None
            else:
                test.what, test.state, test.start, test.steps = head.group(2), "running", now, []
                test.good = test.bad = 0
                self.current = test
        elif line[:8] in STEPS and self.current:
            self.step(self.current, STEPS[line[:8]], line[8:].strip(), now)
        elif LIVE_RE.match(line):
            self.live[line.split(":")[0]] = line
        elif line.startswith("WARNING:"):
            self.warning = line
        else:
            end = SUMMARY_RE.match(line)
            test = self.find(end.group(1)) if end else None
            if test and end.group(2) != "NOT RUN":  # the firmware has the last word
                test.state, test.top_clock = end.group(2), end.group(4) or ""

    def step(self, test: Test, kind: str, text: str, now: float) -> None:
        if text.startswith("LIMIT: "):
            kind, text = "limit", text[len("LIMIT: "):]
        elif test.hung and "this is its limit" in text:
            # Above the firmware's clock a stall only marks the limit.
            for step in test.steps:
                if step.kind == "fail" and "hung here" in step.text:
                    step.kind = "limit"
            test.state = "SKIP" if any(s.kind == "skip" for s in test.steps) else "PASS"
            kind = "limit"
        test.add(kind, text, now)


# ------------------------------------------------------------------ drawing

UTF8 = {"ok": "✓", "fail": "✗", "skip": "–", "warn": "!", "doing": "·", "info": " ", "limit": "▲", "waiting": "○",
        "spin": "⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏", "full": "█", "empty": "░", "rule": "─", "bar": "│", "up": "↑↓"}
ASCII = {"ok": "+", "fail": "X", "skip": "-", "warn": "!", "doing": ".", "info": " ", "limit": "^", "waiting": "o",
         "spin": "|/-\\", "full": "#", "empty": ".", "rule": "-", "bar": "|", "up": "up/down"}
STATE_KIND = {"PASS": "ok", "FAIL": "fail", "SKIP": "skip"}
STEP_STYLE = {"ok": "text", "fail": "fail", "skip": "skip", "warn": "skip", "doing": "dim", "info": "dim", "limit": "limit"}
LIST_WIDTH = 30
MIN_SIZE = (64, 16)

Segment = tuple[str, str]  # text, style
Row = list[Segment]


@dataclass
class View:
    selected: Optional[str] = None  # None: follow the running test
    scroll: int = 0                 # lines up from the end of the steps
    show_log: bool = False
    max_scroll: int = 0             # set by frame(), like the next three
    page: int = 10
    log_length: int = 0
    shown: str = ""                 # test in the right half, set by frame()


def fit(row: Row, width: int) -> Row:
    """Exactly `width` characters."""
    out, left = [], width
    for text, style in row:
        if len(text) > left:
            text = text[:left]
        if text:
            out.append((text, style))
        left -= len(text)
    if left:
        out.append((" " * left, "text"))
    return out


def spread(left: Row, right: Row, width: int) -> Row:
    room = width - sum(len(text) for text, _ in right)
    return fit(left, max(room, 0)) + fit(right, min(width, width - room))


def seconds(value: float) -> str:
    return f"{value:.1f} s" if value < 60 else f"{int(value) // 60}:{int(value) % 60:02d}"


def spinner(glyphs: dict, now: float) -> str:
    return glyphs["spin"][int(now * 8) % len(glyphs["spin"])]


def list_rows(report: Report, view: View, glyphs: dict, now: float) -> tuple[list[Row], int]:
    """Done, running and coming tests; and the row of the shown one."""
    rows, at = [], 0
    done = [t for t in report.tests if t.state in STATE_KIND]
    running = [t for t in report.tests if t.state == "running"]
    coming = [t for t in report.tests if t.state == "waiting"]
    for label, tests in (("DONE", done), ("NOW", running), ("TO COME", coming)):
        if not tests:
            continue
        rows.append([(f" {label}", "label")])
        for test in tests:
            mark = " "
            if test.name == view.shown:
                at, mark = len(rows), ">"
            kind = STATE_KIND.get(test.state)
            if kind:
                icon, style, name_style = glyphs[kind], kind, "text"
                right = seconds(test.seconds or 0.0)
                note = {"FAIL": "hung" if test.hung else "FAIL", "SKIP": "skipped"}.get(test.state, "")
                note = note or test.top_clock
            elif test.state == "running":
                icon, style, name_style = spinner(glyphs, now), "doing", "title"
                right, note = seconds(now - test.start), ""
            else:
                icon, style, name_style, right, note = glyphs["waiting"], "dim", "dim", "", ""
            selected = "select" if mark == ">" else None
            rows.append(spread([(mark, "doing"), (icon + " ", style), (f"{test.name:<8}", selected or name_style),
                                (f" {note}", style)], [(right, "dim")], LIST_WIDTH - 1))
    return rows, at


def step_rows(test: Test, width: int, glyphs: dict, now: float) -> list[Row]:
    rows = []
    for i, step in enumerate(test.steps):
        active = step.kind == "doing" and step.seconds is None and test.state == "running"
        icon, style, time_text = glyphs[step.kind], STEP_STYLE[step.kind], ""
        if active:
            icon, style, time_text = spinner(glyphs, now), "doing", seconds(now - step.start)
        elif step.stalled:
            icon, style = glyphs["fail"], "limit" if test.state != "FAIL" else "fail"
        elif step.kind == "doing" and (step.seconds or 0.0) >= 0.1:
            time_text = seconds(step.seconds)
        icon_style = style if step.kind != "ok" else "ok"
        room = max(width - 3 - 8, 10)
        for n, part in enumerate(textwrap.wrap(step.text, room) or [""]):
            left = [(f"{icon if n == 0 else ' '}  ", icon_style), (part, style)]
            rows.append(spread(left, [(time_text if n == 0 else "", "dim")], width))
    return rows


def words_row(test: Test) -> Row:
    """Memory reads of the whole test so far, good and bad."""
    total = test.good + test.bad
    if not total:
        return []
    share = 100 * test.good / total
    percent = "100%" if not test.bad else f"{min(share, 99.9999):.4f}%"
    return [("reads  ", "dim"), (f"{test.good:,} good", "ok"), ("   ", "dim"),
            (f"{test.bad:,} bad", "fail" if test.bad else "dim"), (f"   {percent} good", "dim")]


def headline(report: Report, glyphs: dict, now: float, notice: str) -> Row:
    """What happens now, or how it ended."""
    if report.verdict:
        names = {s: ", ".join(t.name for t in report.tests if t.state == s) for s in STATE_KIND}
        text = {"PASS": f"every test passed ({report.count('PASS')})",
                "FAIL": f"failed: {names['FAIL']}" + (f"; skipped: {names['SKIP']}" if names["SKIP"] else ""),
                "INCOMPLETE": f"nothing failed, but skipped: {names['SKIP']}"}[report.verdict]
        style = {"PASS": "ok", "FAIL": "fail", "INCOMPLETE": "skip"}[report.verdict]
        return [(f" {report.verdict} ", style + "_box"), (f"  {text}", style)]
    if notice:
        return [(f" {notice}", "skip")]
    if report.started is None:
        return [(f" {spinner(glyphs, now)} waiting for the board's first message", "doing")]
    test = report.current
    if not test or test.state != "running":
        return [(f" {spinner(glyphs, now)} starting the next test", "doing")]
    last = test.steps[-1] if test.steps else None
    text = last.text if last and last.kind == "doing" else test.what
    return [(f" {spinner(glyphs, now)} {test.name}: {text}", "doing")]


def frame(report: Report, view: View, width: int, height: int, now: float, glyphs: dict = UTF8,
          notice: str = "", port: str = "") -> list[Row]:
    if width < MIN_SIZE[0] or height < MIN_SIZE[1]:
        rows = [headline(report, glyphs, now, notice), [(f" Make the window at least {MIN_SIZE[0]} x {MIN_SIZE[1]}", "dim")]]
        return [fit(row, width) for row in (rows + [[]] * height)[:height]]

    # ---- top: overall result
    total, done = len(report.tests), sum(t.state in STATE_KIND for t in report.tests)
    elapsed = (report.ended or now) - (report.started if report.started is not None else now)
    top = [spread([(" H7 Prototype hardware test", "title")], [(f"{port}  {seconds(elapsed)} ", "dim")], width)]
    bar = max(width - 48, 10)
    full = bar * done // max(total, 1)
    top.append(fit([(" ", "text"), (glyphs["full"] * full, "fail" if report.count("FAIL") else "ok"),
                    (glyphs["empty"] * (bar - full), "dim"), (f"  {done}/{total}", "title"),
                    (f"   {report.count('PASS')} passed", "ok"),
                    (f"  {report.count('FAIL')} failed", "fail" if report.count("FAIL") else "dim"),
                    (f"  {report.count('SKIP')} skipped", "skip" if report.count("SKIP") else "dim")], width))
    top.append(fit(headline(report, glyphs, now, notice), width))
    top.append([(glyphs["rule"] * width, "dim")])

    # ---- bottom: live values, keys
    bottom = [[(glyphs["rule"] * width, "dim")]]
    if report.warning:
        bottom += [fit([(f" {part}", "skip")], width) for part in textwrap.wrap(report.warning, width - 2)[:2]]
    bottom += [fit([(f" {text}", "live")], width) for text in list(report.live.values())[-LIVE_LINES:]]
    keys = (f" {glyphs['up']} scroll   b/space page   g/G start/end   l steps" if view.show_log else
            f" {glyphs['up']} test   b/space scroll   f follow   l full log")
    bottom.append(fit([(keys + ("   r run again" if report.verdict else "") + "   q quit", "dim")], width))

    # ---- middle: tests on the left, steps of one on the right
    room = height - len(top) - len(bottom)
    shown = report.find(view.selected) if view.selected else None
    if shown is None:
        shown = report.current or next((t for t in report.tests if t.state == "FAIL"), None) if report.verdict else report.current
        shown = shown or next((t for t in reversed(report.tests) if t.state in STATE_KIND), report.tests[0])
    view.shown = shown.name
    right_width = width - LIST_WIDTH - 2
    if view.show_log:
        title: Row = [("What the board sent", "title")]
        detail = [fit([(part, "fail" if line.startswith("  FAIL") else "text")], right_width)
                  for line in report.log for part in (textwrap.wrap(line, right_width, drop_whitespace=False) or [""])]
    else:
        style = {"PASS": "ok", "FAIL": "fail", "SKIP": "skip", "running": "doing"}.get(shown.state, "dim")
        title = [(f"{shown.name}  ", "title"), (f"{ {'running': 'running', 'waiting': 'to come'}.get(shown.state, shown.state)}  ", style),
                 (shown.what, "dim")]
        detail = step_rows(shown, right_width, glyphs, now) or [[("Not started yet.", "dim")]]
    words = [] if view.show_log else words_row(shown)
    space = room - 2
    if view.show_log:
        if view.scroll:  # stay on the same lines while new ones arrive
            view.scroll += len(detail) - view.log_length
        view.log_length = len(detail)
        if view.scroll:
            title = title + [(f"   {min(view.scroll, max(len(detail) - space, 0))} lines below", "dim")]
    view.page = max(space - 1, 1)
    view.max_scroll = max(len(detail) - space, 0)
    view.scroll = min(max(view.scroll, 0), view.max_scroll)
    first = max(len(detail) - space - view.scroll, 0)
    right = [title, words] + detail[first:first + space]

    left, at = list_rows(report, view, glyphs, now)
    skip = min(max(at - room + 2, 0), max(len(left) - room, 0))
    left = left[skip:]
    middle = []
    for i in range(room):
        middle.append(fit(left[i] if i < len(left) else [], LIST_WIDTH) + [(glyphs["bar"] + " ", "dim")] +
                      fit(right[i] if i < len(right) else [], right_width))
    return top + middle + bottom


def summary(report: Report) -> list[str]:
    """For the scrollback, after the window closed."""
    lines = []
    for test in report.tests:
        state = test.state if test.state in STATE_KIND else "NOT RUN"
        extra = f", passed up to {test.top_clock}" if test.top_clock else ""
        lines.append(f"  {test.name:<8} {state}{' (hung)' if test.hung and state == 'FAIL' else ''}{extra}")
        if test.good + test.bad:
            lines.append(f"             reads: {test.good:,} good, {test.bad:,} bad")
        lines += [f"             warning: {step.text}" for step in test.steps if step.kind == "warn"]
        if state != "PASS":
            lines += [f"             {step.text}" for step in test.steps if step.kind in ("fail", "skip")]
    return lines


# ------------------------------------------------------------------ terminal

def available() -> bool:
    """A real terminal that curses can drive (not Windows, a pipe or CI)."""
    if not (sys.stdin.isatty() and sys.stdout.isatty()) or os.environ.get("TERM", "dumb") == "dumb":
        return False
    try:
        import curses
        curses.setupterm()
    except Exception:  # no curses, or no terminfo entry
        return False
    return True


def run(port, names: list[str], reset: Callable[[], None], timeout: float, manual_reset: bool = False,
        clock: Callable[[], float] = time.monotonic) -> Report:
    """Resets the board and shows its report until the user quits. `port` is an
    open pyserial port or SwdLink with a short read timeout. The verdict is None when the
    user quit early or the board never finished."""
    import curses

    report = Report(names, clock())

    def main(screen) -> None:
        nonlocal report
        curses.curs_set(0)
        screen.nodelay(True)
        styles = make_styles(curses)
        view, buffer, heard = View(), b"", clock()
        utf8 = "utf" in locale.getpreferredencoding(False).lower()

        def draw(notice: str = "") -> None:
            height, width = screen.getmaxyx()
            rows = frame(report, view, width, height, clock(), UTF8 if utf8 else ASCII, notice, getattr(port, "port", "") or "")
            screen.erase()
            for y, row in enumerate(rows):
                x = 0
                for text, style in row:
                    try:
                        screen.addstr(y, x, text, styles.get(style, 0))
                    except curses.error:
                        pass  # the last cell of the window
                    x += len(text)
            screen.refresh()

        draw("Press the board's RESET button now." if manual_reset else "resetting the board")
        reset()
        while True:
            buffer += port.read(max(1, min(getattr(port, "in_waiting", 256) or 1, 4096)))
            *lines, buffer = buffer.split(b"\n")
            for raw in lines:
                report.feed(raw.decode("ascii", "replace").rstrip("\r"), clock())
                heard = clock()

            now, notice = clock(), ""
            if report.verdict is None:
                if now - report.begun > timeout:
                    notice = "The board did not finish. q quits; the steps show how far it came."
                if report.started is None and now - report.begun > SILENCE_S:
                    notice = ("Press the board's RESET button now." if manual_reset else
                              getattr(port, "silence_help",
                                      "Nothing from the board: check power on J13 and the serial wires on P5/P6."))
                elif report.started is not None and now - heard > STUCK_S:
                    notice = f"No news from the board for {now - heard:.0f} s. r resets it and starts again, q quits."
            stuck = report.verdict is None and now - heard > STUCK_S
            key = screen.getch()
            while key != -1:
                if key in (ord("q"), ord("Q")):
                    return
                if key in (ord("r"), ord("R")) and (report.verdict or stuck):
                    if stuck:
                        reset()  # a stuck board does not read keys
                    else:
                        port.write(b"r")
                    report, view, heard, stuck = Report([t.name for t in report.tests], clock()), View(), clock(), False
                    notice = ""
                else:
                    press(curses, key, report, view)
                key = screen.getch()
            draw(notice)

    locale.setlocale(locale.LC_ALL, "")
    try:
        curses.wrapper(main)
    except KeyboardInterrupt:
        pass
    return report


def press(curses, key: int, report: Report, view: View) -> None:
    order = [t.name for state in (tuple(STATE_KIND), ("running",), ("waiting",)) for t in report.tests if t.state in state]
    if view.show_log and key in (curses.KEY_UP, ord("k")):
        view.scroll = min(view.scroll + 1, view.max_scroll)  # the mouse wheel sends these keys too
    elif view.show_log and key in (curses.KEY_DOWN, ord("j")):
        view.scroll = max(view.scroll - 1, 0)
    elif key in (curses.KEY_UP, curses.KEY_DOWN, ord("k"), ord("j")):
        at = order.index(view.shown) if view.shown in order else 0
        at += -1 if key in (curses.KEY_UP, ord("k")) else 1
        view.selected, view.scroll, view.show_log = order[min(max(at, 0), len(order) - 1)], 0, False
    elif key in (curses.KEY_PPAGE, ord("b")):
        view.scroll = min(view.scroll + view.page, view.max_scroll)
    elif key in (curses.KEY_NPAGE, ord(" ")):
        view.scroll = max(view.scroll - view.page, 0)
    elif key in (curses.KEY_HOME, ord("g")):
        view.scroll = view.max_scroll
    elif key in (curses.KEY_END, ord("G")):
        view.scroll = 0
    elif key in (ord("f"), ord("F")):
        view.selected, view.scroll, view.show_log = None, 0, False
    elif key in (ord("l"), ord("L")):
        view.show_log, view.scroll = not view.show_log, 0


def make_styles(curses) -> dict[str, int]:
    colours = {"ok": curses.COLOR_GREEN, "fail": curses.COLOR_RED, "skip": curses.COLOR_YELLOW,
               "limit": curses.COLOR_MAGENTA, "doing": curses.COLOR_CYAN, "live": curses.COLOR_BLUE}
    styles = {"text": curses.A_NORMAL, "dim": curses.A_DIM, "title": curses.A_BOLD, "label": curses.A_DIM | curses.A_BOLD,
              "select": curses.A_REVERSE}
    if curses.has_colors():
        curses.start_color()
        curses.use_default_colors()
        for number, (name, colour) in enumerate(colours.items(), 1):
            curses.init_pair(number, colour, -1)
            styles[name] = curses.color_pair(number)
    for name in colours:
        styles.setdefault(name, curses.A_NORMAL)
    styles["fail"] |= curses.A_BOLD
    styles["doing"] |= curses.A_BOLD
    for name in ("ok", "fail", "skip"):
        styles[name + "_box"] = styles[name] | curses.A_REVERSE | curses.A_BOLD
    return styles
