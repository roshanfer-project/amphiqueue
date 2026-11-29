"""Writes the SVG diagrams for benchmarks/rlp-core/docs next to this script.

Run: python3 gen_svgs.py"""
import os
from html import escape

OUT = os.path.dirname(os.path.abspath(__file__))
FONT = 'font-family="Helvetica, Arial, sans-serif"'
INK, MUTED, CORE, SIDE = "#1f2937", "#6b7280", "#e8f0fe", "#fef3e2"
CORE_LINE, SIDE_LINE = "#4a7bd0", "#d08a2a"


class Svg:
    def __init__(self, w, h):
        self.w, self.h, self.parts = w, h, []

    def add(self, s):
        self.parts.append(s)

    def box(self, x, y, w, h, lines, fill="#ffffff", line=INK, bold=False, r=8):
        self.add(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="{r}" '
                 f'fill="{fill}" stroke="{line}" stroke-width="1.5"/>')
        n = len(lines)
        for i, t in enumerate(lines):
            ty = y + h / 2 + (i - (n - 1) / 2) * 16 + 5
            wt = "bold" if (bold and i == 0) else "normal"
            size = 13 if i == 0 else 11.5
            color = INK if i == 0 else MUTED
            self.text(x + w / 2, ty, t, size=size, weight=wt, color=color)

    def group(self, x, y, w, h, title, fill, line):
        self.add(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="12" '
                 f'fill="{fill}" stroke="{line}" stroke-width="1.5" '
                 f'stroke-dasharray="6 4"/>')
        self.text(x + 12, y + 20, title, size=13, weight="bold", color=line,
                  anchor="start")

    def text(self, x, y, t, size=12, weight="normal", color=INK, anchor="middle",
             italic=False):
        st = ' font-style="italic"' if italic else ""
        self.add(f'<text x="{x}" y="{y}" {FONT} font-size="{size}" '
                 f'font-weight="{weight}" fill="{color}" text-anchor="{anchor}"'
                 f'{st}>{escape(t)}</text>')

    def arrow(self, x1, y1, x2, y2, label=None, lx=None, ly=None, anchor="middle",
              dashed=False, color=INK):
        dash = ' stroke-dasharray="5 4"' if dashed else ""
        self.add(f'<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{color}" '
                 f'stroke-width="1.5" marker-end="url(#a)"{dash}/>')
        if label:
            labels = label if isinstance(label, list) else [label]
            lx = (x1 + x2) / 2 if lx is None else lx
            ly = (y1 + y2) / 2 - 6 if ly is None else ly
            for i, t in enumerate(labels):
                self.text(lx, ly + i * 15, t, size=11.5, color=MUTED,
                          anchor=anchor)

    def path(self, d, label=None, lx=0, ly=0, anchor="middle"):
        self.add(f'<path d="{d}" fill="none" stroke="{INK}" stroke-width="1.5" '
                 f'marker-end="url(#a)"/>')
        if label:
            for i, t in enumerate(label if isinstance(label, list) else [label]):
                self.text(lx, ly + i * 15, t, size=11.5, color=MUTED,
                          anchor=anchor)

    def dot(self, x, y, end=False):
        if end:
            self.add(f'<circle cx="{x}" cy="{y}" r="9" fill="none" stroke="{INK}" '
                     f'stroke-width="1.5"/>')
        self.add(f'<circle cx="{x}" cy="{y}" r="{5 if end else 7}" fill="{INK}"/>')

    def save(self, name):
        head = (f'<svg xmlns="http://www.w3.org/2000/svg" width="{self.w}" '
                f'height="{self.h}" viewBox="0 0 {self.w} {self.h}">'
                '<defs><marker id="a" viewBox="0 0 10 10" refX="9" refY="5" '
                'markerWidth="7" markerHeight="7" orient="auto-start-reverse">'
                f'<path d="M0,0 L10,5 L0,10 z" fill="{INK}"/></marker></defs>'
                f'<rect width="100%" height="100%" fill="#ffffff"/>')
        with open(f"{OUT}/{name}", "w") as f:
            f.write(head + "".join(self.parts) + "</svg>\n")


# 1. Overview
s = Svg(900, 260)
s.group(10, 10, 360, 240, "Sidecar (one thread)", SIDE, SIDE_LINE)
s.group(500, 10, 390, 240, "rlp::Core (owned by the EventLoop)", CORE, CORE_LINE)
s.box(30, 50, 130, 54, ["EventLoop", "io_uring"])
s.box(220, 50, 130, 54, ["State"])
s.box(120, 165, 150, 54, ["State::apply"])
s.box(520, 50, 140, 54, ["handlers", "on_*(…)"])
s.box(720, 50, 150, 54, ["Actions", "send[ ] · release"])
s.arrow(160, 77, 218, 77, "events")
s.arrow(350, 77, 518, 77, ["on_*(…, now, acts)"], lx=435, ly=69)
s.arrow(660, 77, 718, 77, "fills", ly=69)
s.path("M795,104 L795,192 L272,192", ["read after the handler returns"],
       lx=600, ly=212)
s.path("M120,200 L95,200 L95,106", ["sendmsg", "forward_request"],
       lx=88, ly=145, anchor="end")
s.save("overview.svg")

# 2. Setup
s = Svg(930, 190)
s.box(10, 20, 150, 50, ["Config", "yaml"])
s.box(10, 115, 150, 50, ["DNS + shuffle", "per route"])
s.box(300, 60, 190, 70, ["CoreConfig", "endpoints · routes", "limits · late_binding · seed"],
      fill=CORE, line=CORE_LINE)
s.box(560, 70, 120, 50, ["rlp::Core"], fill=CORE, line=CORE_LINE)
s.box(770, 55, 150, 80, ["ConnectionPools", "built in replica order", "pool index = Replica"],
      fill=SIDE, line=SIDE_LINE)
s.arrow(160, 45, 298, 80, "config_to_core", lx=225, ly=48)
s.arrow(160, 140, 298, 112, "resolved_core_config", lx=228, ly=150)
s.arrow(490, 95, 558, 95)
s.arrow(680, 95, 768, 95, "replicas(route)", lx=724, ly=87)
s.save("setup.svg")

# 3. Actions
s = Svg(860, 170)
s.box(10, 45, 140, 80, ["Actions", "filled by one", "handler call"],
      fill=CORE, line=CORE_LINE)
s.box(220, 15, 250, 54, ["release", "Release{id, route, replica} · ≤ 1"])
s.box(220, 100, 250, 54, ["send[0..n)", "Datagram{addr, bytes} · ≤ 32"])
s.box(560, 15, 290, 54, ["1st: forward the sub-request",
                         "get_egress_rpc → pool → get_any_conn"], fill=SIDE, line=SIDE_LINE)
s.box(560, 100, 290, 54, ["2nd: send each datagram",
                          "copy to UDP buffer → sendmsg"], fill=SIDE, line=SIDE_LINE)
s.arrow(150, 70, 218, 42)
s.arrow(150, 100, 218, 127)
s.arrow(470, 42, 558, 42, "State::apply", ly=34)
s.arrow(470, 127, 558, 127, "State::apply", ly=119)
s.save("actions.svg")


# 4/5. Vertical state machines
def vstates(name, w, states, edges, extra=None):
    h = 100 + len(states) * 110
    s = Svg(w, h)
    x, bw = 40, 170
    cx = x + bw / 2
    s.dot(cx, 25)
    ys = []
    for i, (title, sub) in enumerate(states):
        y = 70 + i * 110
        ys.append(y)
        s.box(x, y, bw, 46, [title] + ([sub] if sub else []), fill=CORE,
              line=CORE_LINE, r=20)
    tops = [32] + [y + 46 for y in ys]
    bottoms = ys + [h - 36]
    for i, lab in enumerate(edges):
        s.arrow(cx, tops[i], cx, bottoms[i] - 2, lab, lx=cx + 22,
                ly=(tops[i] + bottoms[i]) / 2 - 4, anchor="start")
    s.dot(cx, h - 25, end=True)
    if extra:
        extra(s, ys, x, bw)
    s.save(name)


vstates("subrequest-states.svg", 620,
        [("Waiting", "for a credit"), ("Released", "sub-request sent"),
         ("Done", "sub-response in")],
        [["on_new_rpc: bind a replica,", "send Credit Request, push to the ppm queue"],
         ["grant (on_datagram): pop the ppm queue,", "unbind, emit Release"],
         ["on_sub_res_in: the parent", "counts as in flight again"],
         ["on_full_res_out(parent):", "erase the parent's fan-out entry"]])


def paused(s, ys, x, bw):
    y = ys[1]
    s.box(470, y, 150, 46, ["Paused", "parent waits on child"], fill=CORE,
          line=CORE_LINE, r=20)
    s.arrow(x + bw, y + 14, 468, y + 14, "grant used by a sub-request", ly=y + 6)
    s.arrow(470, y + 32, x + bw + 2, y + 32, "on_sub_res_in", ly=y + 50)


vstates("credit-states.svg", 640,
        [("Queued", "in CreditQueue"), ("InFlight", "grant sent")],
        [["Credit Request (on_datagram):", "update_limits, push"],
         ["under the endpoint's and the pod's", "limits: send Grant (16/4/1)"],
         ["on_full_res_out or a Credit Return:", "frees a slot for the next grant"]],
        paused)

def sequence(name, w, cols, msgs, note_x, dash_col=None):
    """Lifelines `cols`, then one row per message; leftward replies from
    column `dash_col` are dashed."""
    top, step = 70, 34
    h = top + len(msgs) * step + 30
    s = Svg(w, h)
    for title, x, fill, line in cols:
        s.add(f'<line x1="{x}" y1="{top - 10}" x2="{x}" y2="{h - 15}" stroke="#c7ccd4" '
              f'stroke-width="1.2" stroke-dasharray="4 4"/>')
        s.box(x - 80, 12, 160, 40, [title], fill=fill, line=line)
    for i, m in enumerate(msgs):
        y = top + 20 + i * step
        if m[0] == "note":
            s.add(f'<rect x="{note_x - 85}" y="{y - 15}" width="170" height="24" rx="4" '
                  f'fill="#fffbe6" stroke="#d4b106"/>')
            s.text(note_x, y + 1, m[1], size=11.5, color=INK, italic=True)
            continue
        a, b, lab = m
        xa, xb = cols[a][1], cols[b][1]
        back = cols[a][1] > cols[b][1] and a == dash_col
        off = 4 if xb > xa else -4
        s.arrow(xa, y, xb - off, y, dashed=back)
        s.text((xa + xb) / 2, y - 6, lab, size=11.5, color=INK)
    s.save(name)


# 6. Sequence
sequence("sequence.svg", 820,
         [("Upstream sidecar", 90, "#ffffff", INK),
          ("Sidecar (State)", 300, SIDE, SIDE_LINE),
          ("rlp::Core", 510, CORE, CORE_LINE),
          ("Downstream sidecar", 720, "#ffffff", INK)],
         [(0, 1, "Credit Request (UDP)"), (1, 2, "on_datagram"),
          (2, 1, "send: Grant"), (1, 0, "Grant"),
          (0, 1, "request (HTTP/2) → app"),
          ("note", "the app calls a downstream"),
          (1, 2, "on_new_rpc"), (2, 1, "send: Credit Request"),
          (1, 3, "Credit Request"), (3, 1, "Grant"), (1, 2, "on_datagram"),
          (2, 1, "release: {id, route, replica}"),
          (1, 3, "sub-request on that replica"),
          (3, 1, "sub-response"), (1, 2, "on_sub_res_in"),
          ("note", "the app answers upstream"),
          (1, 2, "on_full_res_out"), (2, 1, "send: next queued Grant, if any")],
         300, dash_col=2)

# 7. Dynamic fan-out: RPC 7 targets Y; X, Y and Z are the endpoint's downstreams
sequence("dfanout.svg", 820,
         [("rlp::Core", 90, CORE, CORE_LINE),
          ("X replica", 300, "#ffffff", INK),
          ("Y replica (dyn_route)", 510, "#ffffff", INK),
          ("Z replica", 720, "#ffffff", INK)],
         [(0, 1, "bind + Credit Request 7"), (0, 2, "bind + Credit Request 7"),
          (0, 3, "bind + Credit Request 7"),
          (1, 0, "Grant: held as a return"), (2, 0, "Grant"),
          (3, 0, "Grant: held as a return"),
          ("note", "all three grants are in"),
          (0, 2, "unbind; Release 7 on Y"),
          (0, 1, "unbind; Credit Return (0x02)"),
          (0, 3, "unbind; Credit Return (0x02)")],
         90)

# 8. Two-level selection: the core picks the replica, the sidecar the connection
s = Svg(920, 270)
s.group(10, 10, 230, 250, "rlp::Core (one route)", CORE, CORE_LINE)
s.box(25, 50, 200, 60, ["bind(route, id)", "least waiting; ties at random"],
      fill="#ffffff", line=CORE_LINE)
s.box(25, 170, 200, 60, ["waiting[replica]", "A = 2, B = 5"],
      fill="#ffffff", line=CORE_LINE)
s.arrow(125, 110, 125, 168, "waiting[A]++", lx=133, ly=144, anchor="start")
s.group(330, 10, 580, 250, "Sidecar: ConnectionPool", SIDE, SIDE_LINE)
s.box(360, 50, 170, 60, ["ReplicaPool A", "index 0"], fill="#ffffff",
      line=SIDE_LINE)
s.box(360, 170, 170, 60, ["ReplicaPool B", "index 1"], fill="#ffffff",
      line=SIDE_LINE)
s.arrow(225, 80, 358, 80, ["Release", "{replica: A}"], lx=285, ly=58)
s.arrow(225, 95, 358, 190, dashed=True)
for i, (t, sub) in enumerate([("fd 12", "busy"), ("fd 13", "idle: picked"),
                              ("fd 14", "idle")]):
    y = 40 + i * 50
    s.box(740, y, 150, 40, [f"{t} ({sub})"], fill="#ffffff",
          line=INK if i == 1 else MUTED, bold=i == 1)
    s.arrow(530, 80, 738, y + 20, dashed=i != 1)
s.text(640, 215, "get_any_conn(): round robin over", size=11.5, color=MUTED)
s.text(640, 231, "the replica's idle connections", size=11.5, color=MUTED)
s.save("two-level.svg")
