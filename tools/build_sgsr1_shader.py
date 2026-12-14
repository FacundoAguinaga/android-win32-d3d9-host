"""Emit the SGSR1 spatial upscaler as Shader Model 3 assembly.

Qualcomm's Snapdragon GSR 1 (BSD-3, sgsr/v1) in neighbor-explicit form: the
reference GLSL/HLSL gathers four texels per gather call and repacks them with
API-dependent swizzles. Here each of the 12 taps of the Lanczos-like kernel is
loaded by its texel offset, and the distances come from the sample position,
so no gather swizzle has to be matched. Constants follow Qualcomm's GLSL
shader (sgsr1_shader_mobile.frag): 0.55 distance scale, std = 2.181818/sum,
delta clamp 23/255, edge threshold 8/255, sharpness 2.0, luma proxy = green.

The kernel runs branchless (the edge gate becomes a step blend) because it is
consumed through the shared D3D9 path; flat areas still evaluate the taps, so
the std and weight sums are guarded against division by zero.

Constants come from the caller, like the FSR1 passes:
  c0 = (input width, input height, 1/width, 1/height)
  c1 = (-0.5, -0.5, edge threshold, edge sharpness)
  c2 = (0.55, 2.181818, delta clamp, 1.0)
  c3 = (512, -512*threshold+0.5, 0.0001, 0.001)
Input: texcoord0 = output uv, sampler s0 at magnification.
Output: upscaled rgb, alpha 1.
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# Tap texel offsets from floor(sample pos): rows -1 and 2 keep columns 0..1,
# rows 0 and 1 keep -1..2 (a 4x4 block minus its corners).
TAPS = [(0, -1), (1, -1), (1, 2), (0, 2),
        (-1, 1), (0, 1), (0, 0), (-1, 0),
        (1, 1), (2, 1), (2, 0), (1, 0)]
CELL = [(0, 0), (1, 0), (0, 1), (1, 1)]  # indices into TAPS below
CELL_IDX = [TAPS.index(c) for c in CELL]
EDGE_A = TAPS.index((0, 0))
EDGE_B = TAPS.index((0, 1))


class Asm:
    def __init__(self):
        self.lines = []
        self.next_reg = 0

    def reg(self):
        r = "r%d" % self.next_reg
        self.next_reg += 1
        return r

    def emit(self, text):
        self.lines.append(text)

    def text(self):
        return "\n".join(self.lines) + "\n"


def main():
    a = Asm()
    a.emit("ps_3_0")
    a.emit("dcl_2d s0")
    a.emit("dcl_texcoord0 v0.xy")
    for i, (ox, oy) in enumerate(TAPS):
        a.emit("def c%d, %g, %g, %g, %g" % (8 + i, ox, oy, ox + 0.5, oy + 0.5))
    a.emit("def c20, 0, 0, 0, 0")
    a.emit("def c21, 1, 1, 1, 1")
    a.emit("def c22, 4, 4, 4, 4")
    a.emit("def c23, 0.25, 0.0001, 0.001, 0")

    r_uv = a.reg(); r_center = a.reg(); r_s = a.reg(); r_f = a.reg()
    r_pl = a.reg(); r_tmp = a.reg(); r_tap = a.reg(); r_uvt = a.reg()
    packs = [a.reg() for _ in range(3)]
    comp = "xyzw"
    def tap_green(idx):
        return "%s.%s" % (packs[idx // 4], comp[idx % 4])

    a.emit("mov %s, v0" % r_uv)
    a.emit("texld %s, %s, s0" % (r_center, r_uv))
    a.emit("mad %s.xy, %s.xy, c0.zw, c1.xy" % (r_s, r_uv))
    a.emit("frc %s, %s" % (r_tmp, r_s))
    a.emit("mov %s.xy, %s.xy" % (r_f, r_s))
    a.emit("add %s.xy, %s.xy, -%s.xy" % (r_f, r_f, r_tmp))
    a.emit("add %s.xy, %s.xy, -%s.xy" % (r_pl, r_s, r_f))
    for i in range(len(TAPS)):
        cdef = "c%d" % (8 + i)
        a.emit("add %s.xy, %s.xy, %s.zw" % (r_uvt, r_f, cdef))
        a.emit("mul %s.xy, %s.xy, c0.zw" % (r_uvt, r_uvt))
        a.emit("texld %s, %s, s0" % (r_tap, r_uvt))
        a.emit("mov %s, %s.y" % (tap_green(i), r_tap))

    r_mean = a.reg(); r_in = a.reg(); r_dev = a.reg()
    a.emit("mov %s.x, %s" % (r_mean, tap_green(CELL_IDX[0])))
    for idx in CELL_IDX[1:]:
        a.emit("add %s.x, %s.x, %s" % (r_mean, r_mean, tap_green(idx)))
    a.emit("mul %s.x, %s.x, c23.x" % (r_mean, r_mean))

    r_sum = a.reg()
    a.emit("mov %s.x, c20.x" % r_sum)
    for i in range(len(TAPS)):
        a.emit("add %s.x, %s, -%s.x" % (r_dev, tap_green(i), r_mean))
        a.emit("mov %s.x, %s.x" % (r_in, r_dev))
        a.emit("max %s.x, %s.x, -%s.x" % (r_in, r_in, r_in))
        a.emit("add %s.x, %s.x, %s.x" % (r_sum, r_sum, r_in))
    r_std = a.reg()
    a.emit("max %s.x, %s.x, c23.y" % (r_sum, r_sum))
    a.emit("rcp %s.x, %s.x" % (r_std, r_sum))
    a.emit("mul %s.x, %s.x, c2.y" % (r_std, r_std))

    r_edge = a.reg()
    a.emit("add %s.x, %s, -%s" % (r_in, tap_green(EDGE_A), tap_green(EDGE_B)))
    a.emit("mov %s.x, %s.x" % (r_edge, r_in))
    a.emit("max %s.x, %s.x, -%s.x" % (r_edge, r_edge, r_edge))
    a.emit("add %s.x, %s.y, -%s" % (r_in, r_center, tap_green(EDGE_B)))
    a.emit("mov %s.x, %s.x" % (r_in, r_in))
    a.emit("max %s.x, %s.x, -%s.x" % (r_in, r_in, r_in))
    a.emit("add %s.x, %s.x, %s.x" % (r_edge, r_edge, r_in))
    a.emit("add %s.x, %s.y, -%s" % (r_in, r_center, tap_green(EDGE_A)))
    a.emit("mov %s.x, %s.x" % (r_in, r_in))
    a.emit("max %s.x, %s.x, -%s.x" % (r_in, r_in, r_in))
    a.emit("add %s.x, %s.x, %s.x" % (r_edge, r_edge, r_in))
    r_k = a.reg()
    a.emit("mad %s.x, %s.x, c3.x, c3.y" % (r_k, r_edge))
    a.emit("max %s.x, %s.x, c20.x" % (r_k, r_k))
    a.emit("min %s.x, %s.x, c21.x" % (r_k, r_k))

    r_min = a.reg(); r_max = a.reg()
    a.emit("add %s.x, %s, -%s.x" % (r_dev, tap_green(CELL_IDX[0]), r_mean))
    a.emit("mov %s.x, %s.x" % (r_min, r_dev))
    a.emit("mov %s.x, %s.x" % (r_max, r_dev))
    for idx in CELL_IDX[1:]:
        a.emit("add %s.x, %s, -%s.x" % (r_dev, tap_green(idx), r_mean))
        a.emit("min %s.x, %s.x, %s.x" % (r_min, r_min, r_dev))
        a.emit("max %s.x, %s.x, %s.x" % (r_max, r_max, r_dev))

    r_wy = a.reg(); r_dx = a.reg(); r_dy = a.reg(); r_x = a.reg()
    r_ca = a.reg(); r_wa = a.reg(); r_wb = a.reg(); r_w = a.reg()
    a.emit("mov %s.x, c20.x" % r_wy)
    a.emit("mov %s.y, c20.x" % r_wy)
    for i in range(len(TAPS)):
        cdef = "c%d" % (8 + i)
        a.emit("add %s.x, %s, -%s.x" % (r_dev, tap_green(i), r_mean))
        a.emit("add %s.x, %s.x, -%s.x" % (r_dx, r_pl, cdef))
        a.emit("add %s.x, %s.y, -%s.y" % (r_dy, r_pl, cdef))
        a.emit("mul %s.x, %s.x, %s.x" % (r_x, r_dx, r_dx))
        a.emit("mad %s.x, %s.x, %s.x, %s.x" % (r_x, r_dy, r_dy, r_x))
        a.emit("mul %s.x, %s.x, c2.x" % (r_x, r_x))
        a.emit("mov %s.x, %s.x" % (r_in, r_dev))
        a.emit("max %s.x, %s.x, -%s.x" % (r_in, r_in, r_in))
        a.emit("mul %s.x, %s.x, %s.x" % (r_ca, r_in, r_std))
        a.emit("min %s.x, %s.x, c21.x" % (r_ca, r_ca))
        a.emit("add %s.x, %s.x, %s.x" % (r_x, r_x, r_ca))
        a.emit("add %s.x, %s.x, -c22.x" % (r_wa, r_x))
        a.emit("mul %s.x, %s.x, %s.x" % (r_wb, r_x, r_wa))
        a.emit("add %s.x, %s.x, -%s.x" % (r_wb, r_wb, r_wa))
        a.emit("mul %s.x, %s.x, %s.x" % (r_wa, r_wa, r_wa))
        a.emit("mul %s.x, %s.x, %s.x" % (r_w, r_wb, r_wa))
        a.emit("add %s.x, %s.x, %s.x" % (r_wy, r_wy, r_w))
        a.emit("mad %s.y, %s.x, %s.x, %s.y" % (r_wy, r_w, r_dev, r_wy))

    r_fy = a.reg()
    a.emit("max %s.x, %s.x, c23.z" % (r_wy, r_wy))
    a.emit("rcp %s.x, %s.x" % (r_fy, r_wy))
    a.emit("mul %s.x, %s.y, %s.x" % (r_fy, r_wy, r_fy))
    a.emit("mul %s.x, %s.x, c1.w" % (r_fy, r_fy))
    a.emit("max %s.x, %s.x, %s.x" % (r_fy, r_fy, r_min))
    a.emit("min %s.x, %s.x, %s.x" % (r_fy, r_fy, r_max))
    a.emit("add %s.x, %s.y, -%s.x" % (r_in, r_center, r_mean))
    a.emit("add %s.x, %s.x, -%s.x" % (r_fy, r_fy, r_in))
    a.emit("min %s.x, %s.x, c2.z" % (r_fy, r_fy))
    a.emit("max %s.x, %s.x, -c2.z" % (r_fy, r_fy))

    r_out = a.reg()
    a.emit("add_sat %s.xyz, %s.xyz, %s.xxx" % (r_out, r_center, r_fy))
    a.emit("lrp %s.xyz, %s.x, %s.xyz, %s.xyz" % (r_out, r_k, r_out, r_center))
    a.emit("mov %s.w, c21.x" % r_out)
    a.emit("mov oC0, %s" % r_out)

    text = a.text()
    assert a.next_reg <= 32, "SM3 temporary limit exceeded: %d" % a.next_reg
    (ROOT / "build").mkdir(exist_ok=True)
    (ROOT / "build" / "sgsr1_asm.txt").write_text(text, encoding="utf-8")
    body = []
    for line in text.splitlines():
        body.append('"%s\\n"' % line.replace("\\", "\\\\").replace('"', '\\"'))
    generated = ("/* Qualcomm Snapdragon GSR 1 kernel (BSD-3), Shader Model 3 assembly.\n"
                 "   Generated by tools/build_sgsr1_shader.py; assembled at run time. */\n"
                 "static const char sgsr1_asm[] =\n" + "\n".join(body) + ";\n")
    (ROOT / "host" / "postfx_sgsr1.inc").write_text(generated, encoding="utf-8")
    print("sgsr1_asm.txt:", len(text), "chars,", text.count(chr(10)), "lines,", a.next_reg, "temporaries")
    print(ROOT / "host" / "postfx_sgsr1.inc")


if __name__ == "__main__":
    main()
