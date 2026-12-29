"""用 Blender 重建 OGPlay 程序图标（assets/icons/ogplay.png），各元素为独立对象。

用法（在仓库根目录）：
  Blender -b --factory-startup -P assets/icons/blender/build_icon.py -- [--render out.png] [--samples N] [--no-save]

重新运行会覆盖同目录的 ogplay_icon.blend；在 Blender 里手工改过样式后请另存。

坐标约定：几何尺寸直接使用原图 1024x1024 的像素坐标（x 向右，y 向下），d 为离观察者的
深度（越大越靠后），100 px = 1 Blender 单位。相机为正交正视，因此渲染与原图逐像素对应。
"""

import math
import os
import sys

import bmesh
import bpy
from mathutils import Vector

HERE = os.path.dirname(os.path.abspath(__file__))
BLEND_PATH = os.path.join(HERE, "ogplay_icon.blend")
SIZE = 1024
PX = 0.01

# ---------------------------------------------------------------- 尺寸（px）
CART_D = 50.0  # 卡带正面深度；底座前壁内侧在 42，卡带紧贴其后
CART_THICK = 108.0
CAP = dict(box=(90.6, 54.4, 933.4, 850.0), r_top=158.0, r_bottom=30.0, bevel=(46.0, 40.0, 14.0, 20.0))
RAIL = dict(x=110.4, bevel=(44.0, 40.0, 20.0, 12.0), drop=1.5)  # 侧轨外缘、倒角、低于正面的深度
NOTCH_Y = 283.0  # 卡带肩部下沿
NOTCH_X = 159.5  # 肩部以下正面与侧轨的棱线
LABEL = dict(box=(198.4, 302.0, 826.8, 656.2), r=49.0, bevel=18.5)
RECESS = dict(box=(197.6, 301.2, 827.6, 657.0), r=50.0, flare=10.5)
DPAD = dict(x=(256.8, 316.4, 395.6, 454.6), y=(389.4, 452.0, 530.4, 592.6), r_out=17.0, r_in=5.0, bevel=13.0)
BUTTONS = {
    "Button_Upper": (717.1, 477.6, 53.0),
    "Button_Lower": (598.5, 546.7, 51.8),
}
BUTTON_BEVEL = 14.0


def loc(x, y, d=0.0):
    return Vector(((x - 512.0) * PX, (512.0 - y) * PX, -d * PX))


# ---------------------------------------------------------------- 场景组织
def reset_scene():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.name = "OGPlay Icon"
    return scene


def new_collection(name, parent=None):
    col = bpy.data.collections.new(name)
    (parent or bpy.context.scene.collection).children.link(col)
    return col


def add_object(name, data, col, origin, parent, material=None):
    obj = bpy.data.objects.new(name, data)
    col.objects.link(obj)
    obj.parent = parent
    obj.location = origin
    if material is not None:
        data.materials.append(material)
    return obj


# ---------------------------------------------------------------- 网格工具
def rounded_box(box, r_top, r_bottom, inset=0.0, seg=24):
    """圆角矩形轮廓，inset > 0 向内收。点数固定，便于逐圈放样。"""
    x0, y0, x1, y1 = box[0] + inset, box[1] + inset, box[2] - inset, box[3] - inset
    rt, rb = max(r_top - inset, 0.5), max(r_bottom - inset, 0.5)
    pts = []
    for cx, cy, r, start in (
        (x1 - rt, y0 + rt, rt, -90), (x1 - rb, y1 - rb, rb, 0),
        (x0 + rb, y1 - rb, rb, 90), (x0 + rt, y0 + rt, rt, 180),
    ):
        for i in range(seg + 1):
            a = math.radians(start + 90.0 * i / seg)
            pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
    return pts


def finish_mesh(name, verts, faces):
    mesh = bpy.data.meshes.new(name)
    mesh.from_pydata(verts, [], faces)
    mesh.validate()
    bm = bmesh.new()
    bm.from_mesh(mesh)
    bmesh.ops.recalc_face_normals(bm, faces=bm.faces)
    bm.to_mesh(mesh)
    bm.free()
    mesh.shade_smooth()
    return mesh


def loft(name, rings, origin):
    """rings：由前到后的点圈 [(x, y, d), ...]，首尾封面。"""
    n = len(rings[0])
    verts = [loc(*p) - origin for ring in rings for p in ring]
    faces = [tuple(range(n - 1, -1, -1))]
    for k in range(len(rings) - 1):
        a, b = k * n, (k + 1) * n
        faces += [(a + i, a + (i + 1) % n, b + (i + 1) % n, b + i) for i in range(n)]
    last = (len(rings) - 1) * n
    faces.append(tuple(range(last, last + n)))
    return finish_mesh(name, verts, faces)


def soft_chamfer(width, depth, r_edge, r_face, steps=10):
    """倒角剖面 [(inset, depth)]，由正面到侧面：正面圆角 r_face，斜面，外缘圆角 r_edge。"""
    def bezier(p0, p1, p2):
        return [tuple((1 - t) ** 2 * a + 2 * t * (1 - t) * b + t * t * c for a, b, c in zip(p0, p1, p2))
                for t in (i / steps for i in range(steps + 1))]
    length = math.hypot(width, depth)
    ux, ud = width / length, depth / length
    return (bezier((width + r_face, 0), (width, 0), (width - ux * r_face, ud * r_face))
            + bezier((ux * r_edge, depth - ud * r_edge), (0, depth), (0, depth + r_edge)))


def slab_rings(box, r_top, r_bottom, bevel, front, back, back_bevel=12.0):
    """正面柔化倒角、背面小圆边的厚板。bevel = (width, depth, r_edge, r_face)。"""
    rings = [(ins, front + d) for ins, d in soft_chamfer(*bevel)]
    for i in range(5):
        a = math.pi / 2 * i / 4
        rings.append((back_bevel * (1 - math.cos(a)), back - back_bevel * (1 - math.sin(a))))
    return [[(x, y, d) for x, y in rounded_box(box, r_top, r_bottom, ins)] for ins, d in rings]


def cutter_rings(box, r, profile):
    """profile：[(d, inset)]，inset < 0 表示向外扩口。"""
    return [[(x, y, d) for x, y in rounded_box(box, r, r, ins)] for d, ins in profile]


# ---------------------------------------------------------------- 曲线工具
def rounded_polygon_curve(name, corners, origin):
    """corners：[(x, y, r)]，生成二维贝塞尔闭合曲线，每个圆角两个控制点。"""
    curve = bpy.data.curves.new(name, "CURVE")
    curve.dimensions = "2D"
    curve.fill_mode = "BOTH"
    spline = curve.splines.new("BEZIER")
    spline.bezier_points.add(len(corners) * 2 - 1)
    n = len(corners)
    for i, (x, y, r) in enumerate(corners):
        p = Vector((x, y))
        to_prev = (Vector(corners[i - 1][:2]) - p).normalized()
        to_next = (Vector(corners[(i + 1) % n][:2]) - p).normalized()
        k = r * (1 - 0.5523)
        for j, (co, hin, hout) in enumerate((
            (p + to_prev * r, p + to_prev * (r + 1), p + to_prev * k),
            (p + to_next * r, p + to_next * k, p + to_next * (r + 1)),
        )):
            bp = spline.bezier_points[i * 2 + j]
            bp.handle_left_type = bp.handle_right_type = "FREE"
            bp.co = loc(*co) - origin
            bp.handle_left = loc(*hin) - origin
            bp.handle_right = loc(*hout) - origin
    spline.use_cyclic_u = True
    spline.resolution_u = 24
    return curve


def circle_curve(name, radius):
    curve = bpy.data.curves.new(name, "CURVE")
    curve.dimensions, curve.fill_mode = "2D", "BOTH"
    spline = curve.splines.new("BEZIER")
    spline.bezier_points.add(3)
    k = 0.5523
    for bp, (x, y) in zip(spline.bezier_points, ((-1, 0), (0, 1), (1, 0), (0, -1))):
        bp.handle_left_type = bp.handle_right_type = "ALIGNED"
        r = radius * PX
        bp.co = (x * r, y * r, 0)
        bp.handle_left = ((x - y * k) * r, (y + x * k) * r, 0)
        bp.handle_right = ((x + y * k) * r, (y - x * k) * r, 0)
    spline.use_cyclic_u = True
    spline.resolution_u = 24
    return curve


def set_chamfer(curve, bevel, thickness):
    """倒角边：bevel 为倒角宽度，轮廓不外扩。Bevel/Extrude 可在曲线属性中继续调整。"""
    curve.bevel_mode = "PROFILE"
    curve.bevel_depth = bevel * PX
    curve.offset = -bevel * PX
    curve.extrude = max(thickness - 2 * bevel, 0.0) / 2 * PX
    curve.bevel_resolution = 10
    profile = curve.bevel_profile
    for x, y in ((0.985, 0.10), (0.90, 0.25), (0.25, 0.90), (0.10, 0.985)):
        profile.points.add(x, y)
    profile.use_sample_straight_edges = True
    profile.use_sample_even_lengths = True
    profile.update()


def add_chamfered(name, curve, col, center, front_d, bevel, thickness, parent, material):
    set_chamfer(curve, bevel, thickness)
    depth = front_d + max(thickness, 2 * bevel) / 2
    return add_object(name, curve, col, loc(center[0], center[1], depth), parent, material)


# ---------------------------------------------------------------- 材质
def srgb(r, g, b):
    def lin(c):
        c /= 255.0
        return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4
    return (lin(r), lin(g), lin(b), 1.0)


def plastic(name, dark, base, light, contact=None, roughness=0.13, specular=0.5):
    """塑料材质。ColorRamp 三个色标分别为背光面、正面、受光面颜色，改色只需改色标。"""
    mat = bpy.data.materials.new(name)
    mat.use_nodes = True
    nodes, links = mat.node_tree.nodes, mat.node_tree.links
    bsdf = next(n for n in nodes if n.type == "BSDF_PRINCIPLED")
    geo = nodes.new("ShaderNodeNewGeometry")
    dot = nodes.new("ShaderNodeVectorMath")
    dot.operation = "DOT_PRODUCT"
    dot.label = "Stylised light direction"
    dot.inputs[1].default_value = Vector((-0.30, -0.70, 0.62)).normalized()
    ramp = nodes.new("ShaderNodeValToRGB")
    ramp.label = "Shade / Face / Lit colour"
    stops = ramp.color_ramp.elements
    stops[0].position, stops[0].color = 0.05, srgb(*dark)
    stops[1].position, stops[1].color = 0.95, srgb(*light)
    mid = stops.new(0.71)
    mid.color = srgb(*base)
    links.new(geo.outputs["Normal"], dot.inputs[0])
    links.new(dot.outputs["Value"], ramp.inputs["Fac"])
    ao = nodes.new("ShaderNodeAmbientOcclusion")
    ao.inputs["Distance"].default_value = 0.30
    ao.samples = 16
    mix = nodes.new("ShaderNodeMix")
    mix.data_type, mix.label = "RGBA", "Contact shade"
    mix.inputs["A"].default_value = srgb(*contact) if contact else tuple(c * 0.12 for c in srgb(*dark)[:3]) + (1.0,)
    gamma = nodes.new("ShaderNodeMath")
    gamma.operation, gamma.label = "POWER", "Contact shade strength"
    gamma.inputs[1].default_value = 1.6
    gamma.location = (-460, -100)
    links.new(ao.outputs["AO"], gamma.inputs[0])
    links.new(gamma.outputs[0], mix.inputs["Factor"])
    links.new(ramp.outputs["Color"], mix.inputs["B"])
    links.new(mix.outputs["Result"], bsdf.inputs["Base Color"])
    bsdf.inputs["Roughness"].default_value = roughness
    bsdf.inputs["Specular IOR Level"].default_value = specular
    mat.diffuse_color = srgb(*base)
    for i, node in enumerate((geo, dot, ramp, mix, bsdf)):
        node.location = (-1160 + i * 260, 200)
    ao.location = (-640, -100)
    return mat


# ---------------------------------------------------------------- 卡带
def sharp_by_angle_group(angle=35.0):
    tree = bpy.data.node_groups.new("Sharp Edges by Angle", "GeometryNodeTree")
    tree.interface.new_socket("Geometry", in_out="INPUT", socket_type="NodeSocketGeometry")
    tree.interface.new_socket("Geometry", in_out="OUTPUT", socket_type="NodeSocketGeometry")
    nodes, links = tree.nodes, tree.links
    gin, gout = nodes.new("NodeGroupInput"), nodes.new("NodeGroupOutput")
    faces = nodes.new("GeometryNodeSetShadeSmooth")
    faces.domain = "FACE"
    edges = nodes.new("GeometryNodeSetShadeSmooth")
    edges.domain = "EDGE"
    edges.inputs["Shade Smooth"].default_value = False
    ang = nodes.new("GeometryNodeInputMeshEdgeAngle")
    cmp = nodes.new("ShaderNodeMath")
    cmp.operation = "GREATER_THAN"
    cmp.inputs[1].default_value = math.radians(angle)
    links.new(gin.outputs[0], faces.inputs[0])
    links.new(faces.outputs[0], edges.inputs[0])
    links.new(ang.outputs[0], cmp.inputs[0])
    links.new(cmp.outputs[0], edges.inputs["Selection"])
    links.new(edges.outputs[0], gout.inputs[0])
    return tree


def profile_depth(profile, inset):
    """soft_chamfer 剖面在给定内收处的深度。"""
    pts = sorted(profile)
    if inset <= pts[0][0]:
        return max(d for i, d in pts if i <= pts[0][0] + 1e-6)
    for (i0, d0), (i1, d1) in zip(pts, pts[1:]):
        if i0 <= inset <= i1 and i1 > i0:
            return d0 + (d1 - d0) * (inset - i0) / (i1 - i0)
    return 0.0


def notch_cutter_mesh(name, front, mirror, origin):
    radius, cove, lip = 26.0, 29.0, 2.4  # 内上圆角、肩部下内凹过渡宽度、开口小圆棱
    cap, rail = soft_chamfer(*CAP["bevel"]), soft_chamfer(*RAIL["bevel"])
    cx, cy = NOTCH_X - radius, NOTCH_Y + radius

    def surface(x, y):
        cap_d = profile_depth(cap, x - CAP["box"][0])
        floor = profile_depth(rail, x - RAIL["x"]) + RAIL["drop"]
        width = cove
        if y >= cy and x > cx:
            s, width = NOTCH_X - x, 2.0
        elif x > cx:
            dist = math.hypot(x - cx, y - cy)
            s = radius - dist
            width = 2.0 + (cove - 2.0) * ((cy - y) / max(dist, 1e-6)) ** 2
        else:
            s = y - NOTCH_Y
        base = cap_d - 0.05 + (s + lip) * 0.85
        if s <= 0:
            return base
        t = min(s / width, 1.0)
        start = cap_d + lip * 0.85
        return start + max(floor - start, 0.5) * math.sin(math.pi / 2 * t)

    ys = [NOTCH_Y - lip + i * 0.8 for i in range(4)] + [NOTCH_Y + 0.6 + i * 1.2 for i in range(28)] + [325, 360, 450, 600, 750, 930]
    us = [i / 40 * 0.97 for i in range(40)] + [0.97 + 0.03 * i / 10 for i in range(11)]
    rows = []
    for y in ys:
        r = radius + lip
        edge = NOTCH_X + lip if y >= cy else cx + math.sqrt(max(r * r - (cy - y) ** 2, 0.0))
        rows.append([(80.0 + (edge - 80.0) * u, y) for u in us])
    nx, ny = len(us), len(ys)
    pts = [(x, y, front + surface(x, y)) for row in rows for x, y in row] + [(x, y, front - 6.0) for row in rows for x, y in row]
    if mirror:
        pts = [(1024.0 - x, y, d) for x, y, d in pts]
    n = nx * ny
    faces = []
    for j in range(ny - 1):
        for i in range(nx - 1):
            q = (j * nx + i, j * nx + i + 1, (j + 1) * nx + i + 1, (j + 1) * nx + i)
            faces += [q, tuple(v + n for v in reversed(q))]
    loop = ([i for i in range(nx)] + [j * nx + nx - 1 for j in range(1, ny)]
            + [(ny - 1) * nx + i for i in range(nx - 2, -1, -1)] + [j * nx for j in range(ny - 2, 0, -1)])
    faces += [(a, a + n, b + n, b) for a, b in zip(loop, loop[1:] + loop[:1])]
    return finish_mesh(name, [loc(*p) - origin for p in pts], faces)


def build_cartridge(col, cutters, root, mat):
    front, back = CART_D, CART_D + CART_THICK
    center = (512.0, 452.0)
    origin = loc(*center, front)
    shell = loft("Cartridge", slab_rings(CAP["box"], CAP["r_top"], CAP["r_bottom"], CAP["bevel"], front, back), origin)
    cart = add_object("Cartridge", shell, col, origin, root, mat)

    def helper(name, rings, mesh=None):
        mesh = mesh or loft(name, rings, origin)
        obj = add_object(name, mesh, cutters, (0, 0, 0), cart, mat)
        obj.display_type = "WIRE"
        obj.hide_render = True
        return obj

    # 肩部以下两侧让出侧轨；切割体的底面就是侧轨表面。
    notches = []
    for s, mirror in (("L", False), ("R", True)):
        obj = helper(f"Cut_Notch_{s}", None, notch_cutter_mesh(f"Cut_Notch_{s}", front, mirror, origin))
        notches.append(obj)

    # 正视轮廓上 90 -> 110 的肩部台阶。
    step = [(60, 283), (90.6, 283), (92, 286.5), (95, 290), (99, 292.8), (103, 296), (106, 300), (108.6, 304.5), (110.2, 311), (110.4, 320), (110.4, 930), (60, 930)]
    steps = []
    for s, pts in (("L", step), ("R", [(1024 - x, y) for x, y in reversed(step)])):
        steps.append(helper(f"Cut_Step_{s}", [[(x, y, d) for x, y in pts] for d in (front - 6, back + 10)]))

    f = RECESS["flare"]
    recess = helper("Cut_Label_Recess", cutter_rings(RECESS["box"], RECESS["r"], [
        (front - 6, -f - 1.5), (front - 0.01, -f - 1.5), (front + 0.7, -f + 0.2), (front + 2.2, -f + 2.0),
        (front + f - 1, -1.0), (front + f + 1, 0.0), (front + 40, 0.0)]))

    for op, obj in [("DIFFERENCE", o) for o in notches + steps] + [("DIFFERENCE", recess)]:
        mod = cart.modifiers.new(obj.name, "BOOLEAN")
        mod.operation, mod.object, mod.solver = op, obj, "EXACT"
    mod = cart.modifiers.new("Sharp Edges", "NODES")
    mod.node_group = sharp_by_angle_group()
    mod = cart.modifiers.new("Weighted Normal", "WEIGHTED_NORMAL")
    mod.keep_sharp = True
    mod.weight = 100
    return cart


# ---------------------------------------------------------------- 底座
RIM_Y = 721.5


def smoothstep(t):
    t = min(max(t, 0.0), 1.0)
    return t * t * t * (t * (6 * t - 15) + 10)


def rim_height(x, d):
    """插槽口沿高度（图像 y）：向后抬高；正面中段下沉露出卡带下缘。"""
    y = RIM_Y - 0.38 * d - 0.00095 * d * d
    if d < 80:
        e = abs(x - 512.0)
        mid = 512.0 - (158.0 + 16.0 * min(d, 42.0) / 42.0)
        y += 32.0 * smoothstep((mid + 32.0 - e) / 64.0)
    return y


def slot_plan(front_x, front_d, r_fx, r_fd, side_x, side_d, back_d, r_bx, r_bd):
    """插槽俯视轮廓右半的分段采样，再镜像成闭合圈。返回 [(x, d)]，段数固定。"""
    def corner(p0, p1, p2, n):
        out = []
        for i in range(n + 1):
            a = math.pi / 2 * i / n
            s, c = 1 - math.cos(a), math.sin(a)  # 椭圆弧
            out.append((p1[0] + (p0[0] - p1[0]) * (1 - c) + (p2[0] - p1[0]) * s,
                        p1[1] + (p0[1] - p1[1]) * (1 - c) + (p2[1] - p1[1]) * s))
        return out
    a0 = (front_x + r_fx, front_d)
    slope = (side_x - front_x) / (side_d - front_d - r_fd)
    p_side = (front_x, front_d + r_fd)
    back_x = front_x + slope * (back_d - front_d - r_fd)
    p_back = (back_x - slope * r_bd, back_d - r_bd)
    half = [(512.0 + (a0[0] - 512.0) * t, front_d) for t in (0, 0.2, 0.4, 0.6, 0.72)]
    half += [(512.0 + (a0[0] - 512.0) * (0.75 + 0.25 * i / 40), front_d) for i in range(40)]
    ctrl = (front_x - slope * r_fd * 0.0, front_d)
    half += corner(a0, ctrl, p_side, 20)
    for i in range(1, 8):
        t = i / 8
        half.append((p_side[0] + (p_back[0] - p_side[0]) * t, p_side[1] + (p_back[1] - p_side[1]) * t))
    half += corner(p_back, (back_x, back_d), (back_x + r_bx, back_d), 14)
    half += [(back_x + r_bx + (512.0 - back_x - r_bx) * t, back_d) for t in (0.3, 0.6)]
    left = half + [(512.0, back_d)]
    right = [(1024.0 - x, d) for x, d in reversed(half[1:])]
    return left + right


def build_base(col, root, mat):
    outer = slot_plan(26.0, 0.0, 88.0, 58.0, 68.0, 205.0, 205.0, 44.0, 40.0)
    inner = slot_plan(86.0, 42.0, 32.0, 34.0, 112.0, 172.0, 172.0, 20.0, 20.0)
    back = 205.0
    rings = []

    # 底面圆角：正视为 110x102 的椭圆角，深度方向收 62。
    def shrink(x, d, k, widen):
        w = 486.0 + widen
        sx = (w - 110.0 * k) / 486.0
        dc = back / 2
        return 512.0 + (x - 512.0) * sx, dc + (d - dc) * (1 - 62.0 * k / dc)
    for i in range(17):
        a = math.pi / 2 * i / 16
        k, y = 1 - math.sin(a), 885.0 + 102.0 * math.cos(a)
        rings.append([(*((lambda p: (p[0], y, p[1]))(shrink(x, d, k, 3.0))),) for x, d in outer])
    rings.append([((lambda p: (p[0], 800.0, p[1]))(shrink(x, d, 0.0, 1.6))) for x, d in outer])

    def lerp(f, i):
        (ox, od), (ix, idp) = outer[i], inner[i]
        return ox + (ix - ox) * f, od + (idp - od) * f

    span = [math.hypot(a[0] - b[0], a[1] - b[1]) for a, b in zip(outer, inner)]
    r_in, n = 6.0, len(outer)
    # 外沿圆棱：正面较锐，转到两侧逐渐变宽。
    r_outs = [9.0 + 7.0 * smoothstep((abs(x - 512.0) - 385.0) / 60.0) for x, _ in outer]
    for s in range(9):  # 外沿圆棱
        a = math.pi / 2 * s / 8
        ring = []
        for i in range(n):
            r_out = r_outs[i]
            x, d = lerp(r_out * (1 - math.cos(a)) / span[i], i)
            ring.append((x, rim_height(x, d) + r_out * (1 - math.sin(a)), d))
        rings.append(ring)
    ring = []
    for i in range(n):
        x, d = lerp((r_outs[i] / span[i] + 1 - r_in / span[i]) / 2, i)
        ring.append((x, rim_height(x, d), d))
    rings.append(ring)
    for s in range(7):  # 内沿圆棱
        a = math.pi / 2 * s / 6
        ring = []
        for i in range(n):
            x, d = lerp(1 - r_in * (1 - math.sin(a)) / span[i], i)
            ring.append((x, rim_height(x, d) + r_in * (1 - math.cos(a)), d))
        rings.append(ring)
    for y in (800.0, 880.0):  # 槽内壁与槽底
        rings.append([(x, y, d) for x, d in inner])

    origin = loc(512.0, 800.0, back / 2)
    mesh = loft("Base", rings, origin)
    # 槽底与内壁之间保持硬边，避免法线渗到口沿。
    base = add_object("Base", mesh, col, origin, root, mat)
    mod = base.modifiers.new("Sharp Edges", "NODES")
    mod.node_group = bpy.data.node_groups["Sharp Edges by Angle"]
    return base


# ---------------------------------------------------------------- 控件
def build_controls(col, root, mats):
    x0, y0, x1, y1 = LABEL["box"]
    r = LABEL["r"]
    center = ((x0 + x1) / 2, (y0 + y1) / 2)
    curve = rounded_polygon_curve("Label_Plate", [(x0, y0, r), (x1, y0, r), (x1, y1, r), (x0, y1, r)], loc(*center))
    label = add_chamfered("Label_Plate", curve, col, center, CART_D, LABEL["bevel"], 40.0, root, mats["label"])

    (a, b, c, d), (e, f, g, h) = DPAD["x"], DPAD["y"]
    o, i = DPAD["r_out"], DPAD["r_in"]
    corners = [(b, e, o), (c, e, o), (c, f, i), (d, f, o), (d, g, o), (c, g, i),
               (c, h, o), (b, h, o), (b, g, i), (a, g, o), (a, f, o), (b, f, i)]
    center = ((a + d) / 2, (e + h) / 2)
    curve = rounded_polygon_curve("DPad", corners, loc(*center))
    dpad = add_chamfered("DPad", curve, col, center, CART_D - 21.0, DPAD["bevel"], 36.0, root, mats["dpad"])

    buttons = []
    for name, (cx, cy, rad) in BUTTONS.items():
        curve = circle_curve(name, rad)
        buttons.append(add_chamfered(name, curve, col, (cx, cy), CART_D - 22.0, BUTTON_BEVEL, 38.0, root, mats["buttons"]))
    return label, dpad, buttons


# ---------------------------------------------------------------- 灯光、相机、渲染
# (名称, 方位角（右为正，超过 90 度为背后）, 仰角, 距离, 宽, 高, 功率)
DIFFUSE_LIGHTS = [
    ("Diffuse_Key", -30, 36, 60, 13.0, 13.0, 12500),
]
GLOSS_LIGHTS = [
    ("Gloss_Top", 0, 45, 40, 60.0, 14.0, 60000),
    ("Gloss_TopLeft", -38, 32, 40, 20.0, 20.0, 230000),
    ("Gloss_TopRight", 38, 32, 40, 20.0, 20.0, 170000),
    ("Gloss_Left", -42, 0, 40, 30.0, 56.0, 42000),
    ("Gloss_Right", 42, 0, 40, 30.0, 56.0, 26000),
    ("Gloss_LowLeft", -117, -42, 40, 34.0, 34.0, 9000),
    ("Gloss_LowRight", 117, -42, 40, 34.0, 34.0, 9000),
]
WORLD_STRENGTH = 0.82


def soften(light):
    """让面光由中心向边缘衰减，高光边界柔和。"""
    light.use_nodes = True
    nodes, links = light.node_tree.nodes, light.node_tree.links
    emission = next(n for n in nodes if n.type == "EMISSION")
    geo = nodes.new("ShaderNodeNewGeometry")
    sep = nodes.new("ShaderNodeSeparateXYZ")
    links.new(geo.outputs["Parametric"], sep.inputs[0])
    waves = []
    for axis in ("X", "Y"):
        mul = nodes.new("ShaderNodeMath")
        mul.operation = "MULTIPLY"
        mul.inputs[1].default_value = math.pi
        sine = nodes.new("ShaderNodeMath")
        sine.operation = "SINE"
        links.new(sep.outputs[axis], mul.inputs[0])
        links.new(mul.outputs[0], sine.inputs[0])
        waves.append(sine)
    prod = nodes.new("ShaderNodeMath")
    prod.operation = "MULTIPLY"
    power = nodes.new("ShaderNodeMath")
    power.operation = "POWER"
    power.inputs[1].default_value = 2.0
    links.new(waves[0].outputs[0], prod.inputs[0])
    links.new(waves[1].outputs[0], prod.inputs[1])
    links.new(prod.outputs[0], power.inputs[0])
    links.new(power.outputs[0], emission.inputs["Strength"])


def add_area(name, col, position, target, size, power, color=(1, 1, 1), size_y=None):
    light = bpy.data.lights.new(name, "AREA")
    light.energy, light.color, light.size = power, color, size
    if size_y:
        light.shape, light.size_y = "RECTANGLE", size_y
    obj = bpy.data.objects.new(name, light)
    col.objects.link(obj)
    obj.location = position
    obj.rotation_euler = (Vector(target) - Vector(position)).to_track_quat("-Z", "Y").to_euler()
    return obj


def build_stage(scene, col, samples, base_only):
    cam = bpy.data.cameras.new("Icon_Camera")
    cam.type, cam.ortho_scale = "ORTHO", SIZE * PX
    cam_obj = bpy.data.objects.new("Icon_Camera", cam)
    col.objects.link(cam_obj)
    cam_obj.location, cam_obj.rotation_euler = (0, -30, 0), (math.pi / 2, 0, 0)
    scene.camera = cam_obj

    # Diffuse_*：只照明，不产生反光。Gloss_*：只产生高光线条，不影响底色。
    def direction(right, up, dist):
        yaw, pitch = math.radians(right), math.radians(up)
        return Vector((math.sin(yaw) * math.cos(pitch), -math.cos(yaw) * math.cos(pitch), math.sin(pitch))) * dist
    for name, right, up, dist, size, size_y, power in DIFFUSE_LIGHTS:
        light = add_area(name, col, direction(right, up, dist), (0, 0, 0), size, power, size_y=size_y)
        light.visible_glossy = False
    for name, right, up, dist, size, size_y, power in GLOSS_LIGHTS:
        light = add_area(name, col, direction(right, up, dist), (0, 0, 0), size, power, size_y=size_y)
        light.visible_diffuse = False
        soften(light.data)
        if name.startswith("Gloss_Low"):  # 只在底座下角形成弧形反光
            light.light_linking.receiver_collection = base_only
            light.data.color = (0.35, 0.75, 1.0)

    world = bpy.data.worlds.new("Icon_World")
    scene.world = world
    world.use_nodes = True
    bg = next(n for n in world.node_tree.nodes if n.type == "BACKGROUND")
    bg.inputs["Color"].default_value = (1.0, 0.95, 0.93, 1)
    bg.inputs["Strength"].default_value = WORLD_STRENGTH
    world.cycles_visibility.glossy = False

    scene.render.engine = "CYCLES"
    scene.cycles.samples = samples
    scene.cycles.use_denoising = True
    scene.cycles.diffuse_bounces = scene.cycles.glossy_bounces = 0  # 避免黄蓝互相串色
    scene.render.film_transparent = True
    scene.render.resolution_x = scene.render.resolution_y = SIZE
    scene.render.resolution_percentage = 100
    scene.render.image_settings.file_format = "PNG"
    scene.render.image_settings.color_mode = "RGBA"
    scene.view_settings.view_transform = "Standard"
    scene.view_settings.look = "None"


def main():
    argv = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
    samples = int(argv[argv.index("--samples") + 1]) if "--samples" in argv else 256
    scene = reset_scene()
    root_col = new_collection("OGPlay_Icon")
    elements = new_collection("Elements", root_col)
    cutters = new_collection("Cartridge_Helpers", root_col)
    stage = new_collection("Stage", root_col)

    root = bpy.data.objects.new("Icon_Root", None)
    root.empty_display_size = 0.5
    root.rotation_euler = (math.pi / 2, 0, 0)  # 局部 XY = 图标平面，局部 +Z 朝向相机
    elements.objects.link(root)

    cream = ((212, 188, 176), (251, 235, 214), (255, 252, 246))
    mats = {
        "base": plastic("Base_Blue", (0, 62, 175), (0, 120, 251), (30, 155, 255)),
        "cartridge": plastic("Cartridge_Yellow", (250, 136, 0), (253, 210, 4), (255, 224, 12), contact=(150, 70, 0)),
        "label": plastic("Label_Blue", (0, 98, 222), (0, 120, 251), (6, 145, 255)),
        "dpad": plastic("DPad_Cream", *cream),
        "buttons": plastic("Buttons_Cream", *cream),
    }
    build_cartridge(elements, cutters, root, mats["cartridge"])
    base = build_base(elements, root, mats["base"])
    build_controls(elements, root, mats)
    cutters.hide_render = cutters.hide_viewport = True
    base_only = bpy.data.collections.new("Light_Link_Base")
    base_only.objects.link(base)
    build_stage(scene, stage, samples, base_only)

    if "--no-save" not in argv:
        bpy.ops.wm.save_as_mainfile(filepath=BLEND_PATH, compress=True)
    if "--render" in argv:
        prefs = bpy.context.preferences.addons["cycles"].preferences
        for kind in ("METAL", "OPTIX", "CUDA", "HIP"):
            try:
                prefs.compute_device_type = kind
            except TypeError:
                continue
            prefs.get_devices()
            scene.cycles.device = "GPU"
            break
        scene.render.filepath = os.path.abspath(argv[argv.index("--render") + 1])
        bpy.ops.render.render(write_still=True)


if __name__ == "__main__":
    main()
