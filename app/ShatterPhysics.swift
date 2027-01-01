// SPDX-License-Identifier: GPL-3.0-only
// How a pane of glass breaks: cracks, pieces and chips (Fracture), and how they fly and fall (ShardSim).
import simd

/// Units: points of the window. x to the right, y DOWN, z towards the viewer. Origin: the pane's upper left corner, z = 0 its middle.
struct GlassVertex {            // 64 bytes, the same layout in Metal: float3 is 16-byte aligned
    var position: SIMD3<Float>  // relative to the shard's centre of mass, in the rest orientation
    var normal: SIMD3<Float>    // outward, flat per face
    var uv: SIMD2<Float>        // where this point of the pane was at rest, 0...1 across and down
    var edge: Float             // 0 on the two big faces, 1 on the broken sides and on the chamfer
    var pad: Float = 0
}
struct Shard {
    var firstVertex: Int, vertexCount: Int   // triangles, no index buffer
    var center: SIMD3<Float>                 // centre of mass at rest
    var area: Float                          // of the outline, square points
    var isChip: Bool                         // tiny splinters and crumbs, born at the cracks
}
struct GlassMesh { var vertices: [GlassVertex]; var shards: [Shard] }
struct Pose { var position: SIMD3<Float>; var rotation: simd_quatf; var visible: Bool }

import Darwin

// MARK: - Coordinate & Winding Convention
//
// Shared.swift coordinates: x right, y DOWN, z towards the viewer.
// Origin: pane's upper-left corner, z = 0 its middle.
//
// Because (x right, y down, z towards viewer) has opposite handedness to a standard
// right-handed frame (x right, y up, z towards viewer), triangle winding is defined
// in a RIGHT-HANDED sense after flipping y -> -y:
//   crossRH(b - a, c - a) mapped back to screen space points along the outward normal.
// Visually on screen from +z, front-face (+z) triangles wind COUNTER-CLOCKWISE
// (2D signed area < 0 in y-down coordinates), back-face (-z) triangles wind CLOCKWISE,
// and every side/chamfer triangle has dot(crossRH(b - a, c - a), outwardNormal) >= 0.

// MARK: - Deterministic PRNG (SplitMix64)

private struct SeededRNG {
    private var state: UInt64

    init(seed: UInt64) {
        self.state = seed == 0 ? 0x9E37_79B9_7F4A_7C15 : seed
    }

    mutating func nextUInt64() -> UInt64 {
        state &+= 0x9E37_79B9_7F4A_7C15
        var z = state
        z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
        z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
        return z ^ (z >> 31)
    }

    mutating func float() -> Float {
        Float(nextUInt64() >> 40) * (1.0 / 16_777_216.0)
    }

    mutating func range(_ lo: Float, _ hi: Float) -> Float {
        lo + (hi - lo) * float()
    }

    mutating func int(_ lo: Int, _ hi: Int) -> Int {
        guard hi > lo else { return lo }
        let span = UInt64(hi - lo + 1)
        return lo + Int(nextUInt64() % span)
    }

    mutating func bool(_ probability: Float) -> Bool {
        float() < probability
    }
}

// MARK: - 2D / 3D Geometry Helpers

@inline(__always)
private func cross2D(_ a: SIMD2<Float>, _ b: SIMD2<Float>) -> Float {
    a.x * b.y - a.y * b.x
}

/// Returns the normal vector of triangle (a, b, c) using a right-handed cross product
/// in (x, -y, z), mapped back to (x, y, z) screen coordinates.
@inline(__always)
private func triangleNormalRH(_ a: SIMD3<Float>, _ b: SIMD3<Float>, _ c: SIMD3<Float>) -> SIMD3<Float> {
    let u = SIMD3<Float>(b.x - a.x, -(b.y - a.y), b.z - a.z)
    let v = SIMD3<Float>(c.x - a.x, -(c.y - a.y), c.z - a.z)
    let n = simd_cross(u, v)
    return SIMD3<Float>(n.x, -n.y, n.z)
}

@inline(__always)
private func signedArea2D(_ poly: [SIMD2<Float>]) -> Float {
    let n = poly.count
    guard n >= 3 else { return 0 }
    var s: Float = 0
    for i in 0..<n {
        let p0 = poly[i]
        let p1 = poly[(i + 1) % n]
        s += cross2D(p0, p1)
    }
    return 0.5 * s
}

@inline(__always)
private func ensureCCWOnScreen(_ poly: inout [SIMD2<Float>]) {
    if signedArea2D(poly) > 0 {
        poly.reverse()
    }
}

private struct PolygonMoments {
    var area: Float
    var centroid: SIMD2<Float>
    var ixx: Float // integral of (y - cy)^2 dA
    var iyy: Float // integral of (x - cx)^2 dA
    var ixy: Float // integral of (x - cx)(y - cy) dA
}

private func computePolygonMoments(_ poly: [SIMD2<Float>]) -> PolygonMoments {
    let n = poly.count
    guard n >= 3 else {
        return PolygonMoments(area: 0, centroid: .zero, ixx: 0, iyy: 0, ixy: 0)
    }
    var sumA: Float = 0
    var sumCx: Float = 0
    var sumCy: Float = 0
    var sumIxx: Float = 0
    var sumIyy: Float = 0
    var sumIxy: Float = 0

    for i in 0..<n {
        let p0 = poly[i]
        let p1 = poly[(i + 1) % n]
        let cr = cross2D(p0, p1)
        sumA += cr
        sumCx += (p0.x + p1.x) * cr
        sumCy += (p0.y + p1.y) * cr
        sumIxx += (p0.y * p0.y + p0.y * p1.y + p1.y * p1.y) * cr
        sumIyy += (p0.x * p0.x + p0.x * p1.x + p1.x * p1.x) * cr
        sumIxy += (p0.x * p1.y + 2 * p0.x * p0.y + 2 * p1.x * p1.y + p1.x * p0.y) * cr
    }

    let signedA = 0.5 * sumA
    if abs(signedA) < 1e-6 {
        var c = SIMD2<Float>.zero
        for p in poly { c += p }
        c /= Float(n)
        return PolygonMoments(area: 0, centroid: c, ixx: 0, iyy: 0, ixy: 0)
    }

    let inv6A = 1.0 / (6.0 * signedA)
    let cx = sumCx * inv6A
    let cy = sumCy * inv6A
    let sign: Float = signedA < 0 ? -1.0 : 1.0
    let area = abs(signedA)

    let ixx0 = sign * sumIxx * (1.0 / 12.0)
    let iyy0 = sign * sumIyy * (1.0 / 12.0)
    let ixy0 = sign * sumIxy * (1.0 / 24.0)

    let ixx = max(0, ixx0 - area * cy * cy)
    let iyy = max(0, iyy0 - area * cx * cx)
    let ixy = ixy0 - area * cx * cy

    return PolygonMoments(area: area, centroid: SIMD2<Float>(cx, cy), ixx: ixx, iyy: iyy, ixy: ixy)
}

@inline(__always)
private func normalizeAngle(_ a: Float) -> Float {
    let twoPi = Float.pi * 2
    var r = a.truncatingRemainder(dividingBy: twoPi)
    if r < 0 { r += twoPi }
    return r
}

@inline(__always)
private func angleDelta(from a: Float, to b: Float) -> Float {
    normalizeAngle(b - a)
}

/// Ray origin `o` in direction `d` (unit) against rectangle `[0, w] x [0, h]`.
private func rayRectHit(origin o: SIMD2<Float>, dir d: SIMD2<Float>, size: SIMD2<Float>) -> (t: Float, point: SIMD2<Float>) {
    var tMin = Float.greatestFiniteMagnitude
    if d.x > 1e-6 {
        tMin = min(tMin, (size.x - o.x) / d.x)
    } else if d.x < -1e-6 {
        tMin = min(tMin, -o.x / d.x)
    }
    if d.y > 1e-6 {
        tMin = min(tMin, (size.y - o.y) / d.y)
    } else if d.y < -1e-6 {
        tMin = min(tMin, -o.y / d.y)
    }
    let t = max(0, tMin)
    let p = SIMD2<Float>(
        min(max(o.x + d.x * t, 0), size.x),
        min(max(o.y + d.y * t, 0), size.y)
    )
    return (t, p)
}

@inline(__always)
private func isOnSameBorder(_ a: SIMD2<Float>, _ b: SIMD2<Float>, size: SIMD2<Float>) -> Bool {
    let eps: Float = 0.05
    if abs(a.x) < eps && abs(b.x) < eps { return true }
    if abs(a.x - size.x) < eps && abs(b.x - size.x) < eps { return true }
    if abs(a.y) < eps && abs(b.y) < eps { return true }
    if abs(a.y - size.y) < eps && abs(b.y - size.y) < eps { return true }
    return false
}

// MARK: - Ear-Clipping Triangulator

/// Checks if point p is inside or on triangle (a, b, c) where (a, b, c) is CCW on screen.
@inline(__always)
private func pointInTriangleCCW(_ p: SIMD2<Float>, _ a: SIMD2<Float>, _ b: SIMD2<Float>, _ c: SIMD2<Float>) -> Bool {
    let eps: Float = 1e-5
    let c1 = cross2D(b - a, p - a)
    let c2 = cross2D(c - b, p - b)
    let c3 = cross2D(a - c, p - c)
    return c1 <= eps && c2 <= eps && c3 <= eps
}

/// Triangulates a simple polygon wound CCW on screen (signedArea < 0).
/// Returns triples of indices into `poly`. Robust against nearly-collinear vertices.
private func triangulateEarClip(_ poly: [SIMD2<Float>]) -> [(Int, Int, Int)] {
    let n = poly.count
    guard n >= 3 else { return [] }
    if n == 3 { return [(0, 1, 2)] }

    var active = Array(0..<n)
    var triangles: [(Int, Int, Int)] = []
    triangles.reserveCapacity(n - 2)

    var guardCount = 0
    let maxGuard = n * n + 16

    while active.count > 3 && guardCount < maxGuard {
        guardCount += 1
        let m = active.count
        var clipped = false

        for pass in 0..<2 {
            let convexEps: Float = pass == 0 ? -1e-5 : 1e-4
            for i in 0..<m {
                let ia = active[(i + m - 1) % m]
                let ib = active[i]
                let ic = active[(i + 1) % m]
                let a = poly[ia]
                let b = poly[ib]
                let c = poly[ic]

                // Must be convex (CCW on screen => cross2D < 0)
                if cross2D(b - a, c - a) >= convexEps {
                    continue
                }

                var containsOther = false
                if pass == 0 {
                    for j in 0..<m {
                        let idx = active[j]
                        if idx == ia || idx == ib || idx == ic { continue }
                        if pointInTriangleCCW(poly[idx], a, b, c) {
                            containsOther = true
                            break
                        }
                    }
                }
                if !containsOther {
                    triangles.append((ia, ib, ic))
                    active.remove(at: i)
                    clipped = true
                    break
                }
            }
            if clipped { break }
        }

        if !clipped {
            // Fallback: pick the most convex-like vertex with smallest |area|
            var bestIdx = 0
            var bestScore = Float.greatestFiniteMagnitude
            for i in 0..<m {
                let a = poly[active[(i + m - 1) % m]]
                let b = poly[active[i]]
                let c = poly[active[(i + 1) % m]]
                let cr = cross2D(b - a, c - a)
                let score = cr < 0 ? abs(cr) : (1e9 + cr)
                if score < bestScore {
                    bestScore = score
                    bestIdx = i
                }
            }
            let ia = active[(bestIdx + m - 1) % m]
            let ib = active[bestIdx]
            let ic = active[(bestIdx + 1) % m]
            triangles.append((ia, ib, ic))
            active.remove(at: bestIdx)
        }
    }

    if active.count == 3 {
        triangles.append((active[0], active[1], active[2]))
    }

    return triangles
}

// MARK: - Polygon Cleaning & Inset Chamfer

private func removeNearDuplicates(_ poly: [SIMD2<Float>], minDist: Float) -> [SIMD2<Float>] {
    var out: [SIMD2<Float>] = []
    out.reserveCapacity(poly.count)
    let minD2 = minDist * minDist
    for p in poly {
        if let last = out.last {
            let d = p - last
            if simd_length_squared(d) < minD2 { continue }
        }
        out.append(p)
    }
    while out.count >= 2 {
        let d = out[out.count - 1] - out[0]
        if simd_length_squared(d) < minD2 {
            out.removeLast()
        } else {
            break
        }
    }
    return out
}

private func isValidInset(_ original: [SIMD2<Float>], _ inset: [SIMD2<Float>]) -> Bool {
    guard inset.count == original.count, inset.count >= 3 else { return false }
    let origArea = signedArea2D(original)
    let insArea = signedArea2D(inset)
    if origArea >= -1e-4 || insArea >= -1e-4 { return false }
    if insArea / origArea < 0.08 { return false }

    // Ensure no edge flipped direction relative to the original edge
    let n = original.count
    for i in 0..<n {
        let d0 = original[(i + 1) % n] - original[i]
        let d1 = inset[(i + 1) % n] - inset[i]
        if simd_dot(d0, d1) <= 0 {
            return false
        }
    }
    return true
}

private func computeInsetPolygon(_ poly: [SIMD2<Float>], chamferDistances: [Float]) -> [SIMD2<Float>]? {
    let n = poly.count
    guard n >= 3 else { return nil }

    var normals: [SIMD2<Float>] = []
    normals.reserveCapacity(n)
    var minEdgeLen = Float.greatestFiniteMagnitude
    for i in 0..<n {
        let d = poly[(i + 1) % n] - poly[i]
        let len = simd_length(d)
        if len < 1e-4 { return nil }
        minEdgeLen = min(minEdgeLen, len)
        // For CCW on screen (y down), outward is (-d.y, d.x), so inward is (d.y, -d.x)
        normals.append(SIMD2<Float>(d.y / len, -d.x / len))
    }

    var scale: Float = 1.0
    for _ in 0..<6 {
        var inset: [SIMD2<Float>] = []
        inset.reserveCapacity(n)
        for i in 0..<n {
            let nPrev = normals[(i + n - 1) % n]
            let nNext = normals[i]
            let cPrev = chamferDistances[(i + n - 1) % n] * scale
            let cNext = chamferDistances[i] * scale
            let c = 0.5 * (cPrev + cNext)

            let bisector = nPrev + nNext
            let bLen = simd_length(bisector)
            let offset: SIMD2<Float>
            if bLen < 1e-3 {
                offset = nNext * c
            } else {
                let m = bisector / bLen
                let denom = max(simd_dot(m, nNext), 0.35)
                let miter = min(c / denom, c * 1.9)
                offset = m * miter
            }
            inset.append(poly[i] + offset)
        }
        if isValidInset(poly, inset) {
            return inset
        }
        scale *= 0.5
    }
    return nil
}

// MARK: - Planar Subdivision Keys

private struct EdgeKey: Hashable {
    let a: Int
    let b: Int
    init(_ u: Int, _ v: Int) {
        if u < v { a = u; b = v } else { a = v; b = u }
    }
}

private struct RayNode {
    var t: Float
    var vertexID: Int
}

private struct CrackSegment {
    var a: SIMD2<Float>
    var b: SIMD2<Float>
    var length: Float
    var distToHit: Float
}

// MARK: - Fracture Builder

enum Fracture {
    static func make(size: SIMD2<Float>, thickness: Float, hit: SIMD2<Float>, seed: UInt64) -> GlassMesh {
        var rng = SeededRNG(seed: seed)
        let w = max(size.x, 8)
        let h = max(size.y, 8)
        let paneSize = SIMD2<Float>(w, h)
        let thick = max(thickness, 0.5)
        let halfT = 0.5 * thick

        // Keep hit strictly inside the pane so every ray has positive length.
        let hitPt = SIMD2<Float>(
            min(max(hit.x, 2.0), w - 2.0),
            min(max(hit.y, 2.0), h - 2.0)
        )

        // Shared vertex table for exact tiling.
        var pts: [SIMD2<Float>] = []
        pts.reserveCapacity(1024)
        func addPoint(_ p: SIMD2<Float>) -> Int {
            let id = pts.count
            pts.append(p)
            return id
        }

        let hitID = addPoint(hitPt)

        // Corner vertices of the pane rectangle.
        let corners: [SIMD2<Float>] = [
            SIMD2<Float>(w, 0),
            SIMD2<Float>(w, h),
            SIMD2<Float>(0, h),
            SIMD2<Float>(0, 0)
        ]
        var cornerIDs: [Int] = []
        var cornerAngles: [Float] = []
        for c in corners {
            cornerIDs.append(addPoint(c))
            cornerAngles.append(normalizeAngle(atan2f(c.y - hitPt.y, c.x - hitPt.x)))
        }

        // 1. Primary radial cracks (14 to 22) around the hit with irregular spacing.
        let numRays = rng.int(14, 22)
        var rayAngles: [Float] = []
        rayAngles.reserveCapacity(numRays)
        let baseStep = (Float.pi * 2) / Float(numRays)
        var angWeights: [Float] = []
        var totalWeight: Float = 0
        for _ in 0..<numRays {
            let wgt = rng.range(0.58, 1.48)
            angWeights.append(wgt)
            totalWeight += wgt
        }
        let startAngle = rng.range(0, Float.pi * 2)
        var accAngle = startAngle
        for i in 0..<numRays {
            rayAngles.append(normalizeAngle(accAngle))
            accAngle += (angWeights[i] / totalWeight) * (Float.pi * 2)
        }
        // Sort strictly ascending in [0, 2*pi).
        rayAngles.sort()
        _ = baseStep

        var rayDirs: [SIMD2<Float>] = []
        var rayMaxT: [Float] = []
        var rayBorderID: [Int] = []
        var rayNodes: [[RayNode]] = []
        rayDirs.reserveCapacity(numRays)
        rayMaxT.reserveCapacity(numRays)
        rayBorderID.reserveCapacity(numRays)
        rayNodes.reserveCapacity(numRays)

        for i in 0..<numRays {
            let dir = SIMD2<Float>(cosf(rayAngles[i]), sinf(rayAngles[i]))
            let hitRes = rayRectHit(origin: hitPt, dir: dir, size: paneSize)
            let bID = addPoint(hitRes.point)
            rayDirs.append(dir)
            rayMaxT.append(hitRes.t)
            rayBorderID.append(bID)
            rayNodes.append([
                RayNode(t: 0.0, vertexID: hitID),
                RayNode(t: 1.0, vertexID: bID)
            ])
        }

        // Helper: get or insert a vertex along ray `rIdx` at physical distance `dist`.
        // Reuses nearby vertices so T-junctions never create microscopic slivers.
        func getOrInsertRayVertex(rayIndex rIdx: Int, distance dist: Float, mergeDist: Float) -> (t: Float, id: Int) {
            let maxD = rayMaxT[rIdx]
            let clamped = min(max(dist, 0), maxD)
            let t = maxD > 1e-4 ? (clamped / maxD) : 0
            let mergeT = maxD > 1e-4 ? (mergeDist / maxD) : 0
            for node in rayNodes[rIdx] {
                if abs(node.t - t) <= mergeT {
                    return (node.t, node.vertexID)
                }
            }
            let pos = hitPt + rayDirs[rIdx] * clamped
            let id = addPoint(pos)
            rayNodes[rIdx].append(RayNode(t: t, vertexID: id))
            rayNodes[rIdx].sort { $0.t < $1.t }
            return (t, id)
        }

        // Helper: collect pane rectangle corners strictly between ray i and ray i+1.
        func cornersInSector(_ i: Int) -> [Int] {
            let a0 = rayAngles[i]
            let a1 = rayAngles[(i + 1) % numRays]
            let span = angleDelta(from: a0, to: a1)
            var found: [(Float, Int)] = []
            for k in 0..<4 {
                let d = angleDelta(from: a0, to: cornerAngles[k])
                if d > 1e-4 && d < span - 1e-4 {
                    found.append((d, cornerIDs[k]))
                }
            }
            found.sort { $0.0 < $1.0 }
            return found.map { $0.1 }
        }

        // 2. Generate broken, unaligned concentric crack distances independently per sector.
        // Growth factor increases outwards: crushed zone near hit, big plates & daggers far away.
        struct SectorBand {
            var r0: Float
            var r1: Float
            var v0L: Int
            var v0R: Int
            var v1L: Int
            var v1R: Int
            var t0L: Float
            var t0R: Float
            var t1L: Float
            var t1R: Float
            var isOuter: Bool
        }

        // Store per-sector cut radii (distance along sector rays, NOT shared between neighbours).
        var sectorCuts: [[(tL: Float, tR: Float, vL: Int, vR: Int, avgR: Float)]] = Array(repeating: [], count: numRays)
        let avgPaneDim = 0.5 * (w + h)

        for i in 0..<numRays {
            let rNext = (i + 1) % numRays
            let maxL = rayMaxT[i]
            let maxR = rayMaxT[rNext]
            let maxAvg = 0.5 * (maxL + maxR)
            let span = angleDelta(from: rayAngles[i], to: rayAngles[rNext])

            // Slight tilt per concentric crack so arcs look organic rather than circular.
            var curR: Float = rng.range(7.0, 12.5)
            // Some sectors are left uncut far out to produce large plates (>8000 sq pts) and long daggers.
            let leaveBigOuterPlate = rng.bool(span > 0.34 ? 0.55 : 0.32)
            let maxCutFrac: Float = leaveBigOuterPlate ? rng.range(0.42, 0.68) : rng.range(0.68, 0.90)
            let maxCutR = min(maxAvg * maxCutFrac, avgPaneDim * 0.95)

            var bandIdx = 0
            while curR < maxCutR {
                let tilt = rng.range(0.84, 1.18)
                let distL = curR * tilt
                let distR = curR / tilt

                if distL >= maxL - 10 || distR >= maxR - 10 {
                    break
                }

                let mergeD: Float = curR < 35 ? 2.5 : 6.0
                let (tL, vL) = getOrInsertRayVertex(rayIndex: i, distance: distL, mergeDist: mergeD)
                let (tR, vR) = getOrInsertRayVertex(rayIndex: rNext, distance: distR, mergeDist: mergeD)

                // Skip degenerate/duplicate cuts
                let prevL = sectorCuts[i].last?.tL ?? 0
                let prevR = sectorCuts[i].last?.tR ?? 0
                if tL > prevL + 1e-3 && tR > prevR + 1e-3 && tL < 0.99 && tR < 0.99 {
                    sectorCuts[i].append((tL: tL, tR: tR, vL: vL, vR: vR, avgR: 0.5 * (distL + distR)))
                }

                // Irregular radial step that grows outwards:
                // tight crushed zone near hit (<45 pts), wide spacing far out.
                let step: Float
                if curR < 22 {
                    step = rng.range(7.5, 13.5)
                } else if curR < 55 {
                    step = rng.range(13.0, 26.0)
                } else if curR < 130 {
                    step = rng.range(26.0, 56.0)
                } else {
                    step = rng.range(52.0, 128.0) * (span < 0.28 ? 1.15 : 1.0)
                }
                curR += step
                bandIdx += 1
                if bandIdx >= 9 { break }
            }
        }

        // 3. Apply slight wandering offset to interior ray vertices (never hit or border).
        // Shared by both adjacent sectors so tiling stays exact.
        var rayOffsets = Array(repeating: [Float](), count: numRays)
        for i in 0..<numRays {
            let count = rayNodes[i].count
            var offs = Array(repeating: Float(0), count: count)
            var wander: Float = 0
            let prevSpan = angleDelta(from: rayAngles[(i + numRays - 1) % numRays], to: rayAngles[i])
            let nextSpan = angleDelta(from: rayAngles[i], to: rayAngles[(i + 1) % numRays])
            let safeAngle = min(prevSpan, nextSpan) * 0.24

            for k in 1..<(count - 1) {
                let t = rayNodes[i][k].t
                let dist = t * rayMaxT[i]
                let step = rng.range(-1.0, 1.0) * min(dist * 0.045, 5.5)
                wander = wander * 0.65 + step
                let maxOff = min(dist * sinf(max(safeAngle, 0.04)), 14.0) * sinf(Float.pi * t)
                offs[k] = min(max(wander, -maxOff), maxOff)
            }
            rayOffsets[i] = offs

            let perp = SIMD2<Float>(-rayDirs[i].y, rayDirs[i].x)
            for k in 1..<(count - 1) {
                let vID = rayNodes[i][k].vertexID
                let p = pts[vID] + perp * offs[k]
                pts[vID] = SIMD2<Float>(min(max(p.x, 1.0), w - 1.0), min(max(p.y, 1.0), h - 1.0))
            }
        }

        // 4. Build cell polygons (vertex ID loops) with optional radial forks inside wider sectors.
        var cells: [[Int]] = []
        cells.reserveCapacity(320)

        for i in 0..<numRays {
            let rNext = (i + 1) % numRays
            let leftNodes = rayNodes[i]
            let rightNodes = rayNodes[rNext]
            let cuts = sectorCuts[i]
            let sectorCorners = cornersInSector(i)
            let span = angleDelta(from: rayAngles[i], to: rayAngles[rNext])

            // Helper to extract ordered vertex IDs along a ray in [tLo, tHi].
            func raySlice(_ rIdx: Int, tLo: Float, tHi: Float, reversed: Bool) -> [Int] {
                let nodes = rayNodes[rIdx]
                var ids: [Int] = []
                for n in nodes where n.t >= tLo - 1e-5 && n.t <= tHi + 1e-5 {
                    ids.append(n.vertexID)
                }
                if reversed { ids.reverse() }
                return ids
            }

            // Decide if this sector has a radial fork starting at some ring cut and running to the border.
            let numBands = cuts.count + 1
            var forkStartBand: Int? = nil
            if numBands >= 3 && span > 0.24 && rng.bool(0.55) {
                forkStartBand = rng.int(1, max(1, min(numBands - 2, 3)))
            }

            // Precompute fork vertices if active (watertight across every forked band).
            var forkVerts: [Int: Int] = [:] // band boundary index (0...cuts.count) -> vertexID
            if let fStart = forkStartBand {
                let fFrac = rng.range(0.36, 0.64)
                for cIdx in (fStart - 1)..<cuts.count {
                    let c = cuts[cIdx]
                    let pMid = pts[c.vL] * (1 - fFrac) + pts[c.vR] * fFrac
                    let jitterMag = min(simd_length(pts[c.vR] - pts[c.vL]) * 0.08, 4.0)
                    let dir = simd_normalize(pts[c.vR] - pts[c.vL])
                    let pClamped = pMid + dir * rng.range(-jitterMag, jitterMag)
                    forkVerts[cIdx] = addPoint(SIMD2<Float>(min(max(pClamped.x, 1), w - 1), min(max(pClamped.y, 1), h - 1)))
                }
                // Outer boundary endpoint for the fork (split along the outer border polyline).
                let b0 = rayBorderID[i]
                let b1 = rayBorderID[rNext]
                var outerChain = [b0] + sectorCorners + [b1]
                // Pick the longest outer segment to split so the fork hits the pane border cleanly.
                var bestSeg = 0
                var bestLen: Float = -1
                for s in 0..<(outerChain.count - 1) {
                    let len = simd_length(pts[outerChain[s + 1]] - pts[outerChain[s]])
                    if len > bestLen { bestLen = len; bestSeg = s }
                }
                let pA = pts[outerChain[bestSeg]]
                let pB = pts[outerChain[bestSeg + 1]]
                let outerForkID = addPoint(pA * (1 - fFrac) + pB * fFrac)
                outerChain.insert(outerForkID, at: bestSeg + 1)

                // Emit all bands of this sector with the fork embedded.
                var tPrevL: Float = 0
                var tPrevR: Float = 0
                for b in 0..<numBands {
                    let isLast = (b == numBands - 1)
                    let tNextL: Float = isLast ? 1.0 : cuts[b].tL
                    let tNextR: Float = isLast ? 1.0 : cuts[b].tR
                    let leftChain = raySlice(i, tLo: tPrevL, tHi: tNextL, reversed: false)
                    let rightChain = raySlice(rNext, tLo: tPrevR, tHi: tNextR, reversed: true)

                    if b < fStart {
                        var poly: [Int] = []
                        poly.append(contentsOf: leftChain)
                        if b == fStart - 1, let fMid = forkVerts[b] {
                            poly.append(fMid)
                        }
                        poly.append(contentsOf: rightChain)
                        cells.append(poly)
                    } else {
                        let fInner = forkVerts[b - 1]
                        let fOuter = isLast ? outerForkID : forkVerts[b]

                        // Left sub-cell
                        var polyL: [Int] = []
                        polyL.append(contentsOf: leftChain)
                        if isLast {
                            for s in 1...(bestSeg + 1) {
                                polyL.append(outerChain[s])
                            }
                        } else if let fo = fOuter {
                            polyL.append(fo)
                        }
                        if let fi = fInner {
                            polyL.append(fi)
                        }
                        // Inner edge back to left start is automatic via closing the loop.
                        cells.append(polyL)

                        // Right sub-cell
                        var polyR: [Int] = []
                        if let fi = fInner {
                            polyR.append(fi)
                        }
                        if let fo = fOuter {
                            polyR.append(fo)
                        }
                        if isLast {
                            for s in (bestSeg + 2)..<(outerChain.count - 1) {
                                polyR.append(outerChain[s])
                            }
                        }
                        polyR.append(contentsOf: rightChain)
                        cells.append(polyR)
                    }

                    tPrevL = tNextL
                    tPrevR = tNextR
                }
            } else {
                // Standard unforked sector bands.
                var tPrevL: Float = 0
                var tPrevR: Float = 0
                for b in 0..<numBands {
                    let isLast = (b == numBands - 1)
                    let tNextL: Float = isLast ? 1.0 : cuts[b].tL
                    let tNextR: Float = isLast ? 1.0 : cuts[b].tR

                    let leftChain = raySlice(i, tLo: tPrevL, tHi: tNextL, reversed: false)
                    let rightChain = raySlice(rNext, tLo: tPrevR, tHi: tNextR, reversed: true)

                    var poly: [Int] = []
                    poly.append(contentsOf: leftChain)
                    if isLast {
                        poly.append(contentsOf: sectorCorners)
                    }
                    poly.append(contentsOf: rightChain)
                    cells.append(poly)

                    tPrevL = tNextL
                    tPrevR = tNextR
                }
            }

            _ = leftNodes
            _ = rightNodes
        }

        // Remove any duplicate consecutive IDs inside each cell.
        for c in 0..<cells.count {
            var cleaned: [Int] = []
            cleaned.reserveCapacity(cells[c].count)
            for id in cells[c] {
                if cleaned.last != id {
                    cleaned.append(id)
                }
            }
            while cleaned.count >= 2 && cleaned.last == cleaned.first {
                cleaned.removeLast()
            }
            cells[c] = cleaned
        }
        cells.removeAll { $0.count < 3 }

        // 5. Subdivide shared interior edges with 3 to 6 slightly jittered points
        //    so long cracks look organically curved/jagged with ZERO gaps or overlaps.
        var edgeSubdivCache: [EdgeKey: [SIMD2<Float>]] = [:]
        var crackSegments: [CrackSegment] = []
        crackSegments.reserveCapacity(cells.count * 3)

        func getSharedInteriorPoints(_ u: Int, _ v: Int) -> [SIMD2<Float>] {
            let key = EdgeKey(u, v)
            if let cached = edgeSubdivCache[key] {
                return u < v ? cached : cached.reversed()
            }
            let pA = pts[key.a]
            let pB = pts[key.b]
            if isOnSameBorder(pA, pB, size: paneSize) {
                edgeSubdivCache[key] = []
                return []
            }
            let d = pB - pA
            let len = simd_length(d)
            if len < 14.0 {
                edgeSubdivCache[key] = []
                crackSegments.append(CrackSegment(a: pA, b: pB, length: len, distToHit: simd_length(0.5 * (pA + pB) - hitPt)))
                return []
            }

            let count: Int
            if len > 75 {
                count = rng.int(4, 6)
            } else if len > 32 {
                count = rng.int(3, 5)
            } else {
                count = rng.int(2, 3)
            }

            let perp = SIMD2<Float>(-d.y / len, d.x / len)
            let maxAmp = min(len * 0.032, 2.1)
            let phase = rng.range(0, Float.pi * 2)

            var interior: [SIMD2<Float>] = []
            interior.reserveCapacity(count)
            for k in 1...count {
                let t = Float(k) / Float(count + 1)
                let env = sinf(Float.pi * t)
                let wave = sinf(Float.pi * t * rng.range(1.6, 2.4) + phase) * 0.45 + rng.range(-0.65, 0.65)
                let p = pA + d * t + perp * (wave * maxAmp * env)
                interior.append(SIMD2<Float>(min(max(p.x, 0), w), min(max(p.y, 0), h)))
            }
            edgeSubdivCache[key] = interior

            // Record crack segments for chip spawning
            let mid = 0.5 * (pA + pB)
            let distH = simd_length(mid - hitPt)
            var prev = pA
            for q in interior {
                crackSegments.append(CrackSegment(a: prev, b: q, length: simd_length(q - prev), distToHit: distH))
                prev = q
            }
            crackSegments.append(CrackSegment(a: prev, b: pB, length: simd_length(pB - prev), distToHit: distH))

            return u < v ? interior : interior.reversed()
        }

        // Expand every cell into its final 2D polygon using shared edge polylines.
        var vertices: [GlassVertex] = []
        vertices.reserveCapacity(cells.count * 48 + 400 * 18)
        var shards: [Shard] = []
        shards.reserveCapacity(cells.count + 400)

        for cell in cells {
            var poly: [SIMD2<Float>] = []
            poly.reserveCapacity(cell.count * 4)
            let m = cell.count
            for i in 0..<m {
                let u = cell[i]
                let v = cell[(i + 1) % m]
                poly.append(pts[u])
                let mids = getSharedInteriorPoints(u, v)
                poly.append(contentsOf: mids)
            }
            poly = removeNearDuplicates(poly, minDist: 0.25)
            guard poly.count >= 3 else { continue }
            ensureCCWOnScreen(&poly)

            let moments = computePolygonMoments(poly)
            guard moments.area > 1.5 else { continue }

            // Irregular chamfer between 0.6 and 1.4 points per edge.
            var chamfers: [Float] = []
            chamfers.reserveCapacity(poly.count)
            let baseChamfer = rng.range(0.6, 1.4)
            for _ in 0..<poly.count {
                chamfers.append(min(max(baseChamfer + rng.range(-0.22, 0.22), 0.6), 1.4))
            }

            let shard = emitExtrudedShard(
                poly: poly,
                chamfers: chamfers,
                centroid: moments.centroid,
                area: moments.area,
                halfThickness: halfT,
                paneSize: paneSize,
                isChip: false,
                intoVertices: &vertices
            )
            if let s = shard {
                shards.append(s)
            }
        }

        // 6. Generate 250 to 450 tiny chips (1.5 to 7 pts) along cracks, denser near the hit.
        let targetChips = rng.int(290, 410)
        if !crackSegments.isEmpty {
            var weights: [Float] = []
            weights.reserveCapacity(crackSegments.count)
            var totalW: Float = 0
            for seg in crackSegments {
                let proximity = 1.0 / (1.0 + seg.distToHit / 75.0)
                let wt = max(seg.length, 0.5) * (0.25 + 2.6 * proximity * proximity)
                weights.append(wt)
                totalW += wt
            }

            // Build CDF for fast deterministic weighted selection.
            var cdf: [Float] = []
            cdf.reserveCapacity(weights.count)
            var acc: Float = 0
            for wt in weights {
                acc += wt / totalW
                cdf.append(acc)
            }

            for _ in 0..<targetChips {
                let u = rng.float()
                var lo = 0
                var hi = cdf.count - 1
                while lo < hi {
                    let mid = (lo + hi) >> 1
                    if cdf[mid] < u { lo = mid + 1 } else { hi = mid }
                }
                let seg = crackSegments[lo]
                let t = rng.float()
                let basePos = seg.a * (1 - t) + seg.b * t
                let dir = simd_length(seg.b - seg.a) > 1e-4 ? simd_normalize(seg.b - seg.a) : SIMD2<Float>(1, 0)
                let perp = SIMD2<Float>(-dir.y, dir.x)
                let pos = basePos + perp * rng.range(-3.0, 3.0)

                // Chip size: 1.5 to 7 points, often splinter-shaped.
                let chipLen = rng.range(1.8, 7.0)
                let chipWid = chipLen * rng.range(0.32, 0.85)
                let nVerts = rng.int(3, 5)
                let rot = atan2f(dir.y, dir.x) + rng.range(-0.6, 0.6)
                let cr = cosf(rot)
                let sr = sinf(rot)

                var chipPoly: [SIMD2<Float>] = []
                chipPoly.reserveCapacity(nVerts)
                for k in 0..<nVerts {
                    let ang = (Float(k) / Float(nVerts)) * Float.pi * 2 + rng.range(-0.35, 0.35)
                    let rx = cosf(ang) * chipLen * 0.5 * rng.range(0.75, 1.15)
                    let ry = sinf(ang) * chipWid * 0.5 * rng.range(0.75, 1.15)
                    let wx = pos.x + rx * cr - ry * sr
                    let wy = pos.y + rx * sr + ry * cr
                    chipPoly.append(SIMD2<Float>(min(max(wx, 0), w), min(max(wy, 0), h)))
                }
                ensureCCWOnScreen(&chipPoly)
                let moments = computePolygonMoments(chipPoly)
                guard moments.area > 0.4 else { continue }

                let chipHalfT = halfT * rng.range(0.45, 0.95)
                let cVal = min(chipWid * 0.22, 0.65)
                let chamfers = Array(repeating: cVal, count: chipPoly.count)

                if let s = emitExtrudedShard(
                    poly: chipPoly,
                    chamfers: chamfers,
                    centroid: moments.centroid,
                    area: moments.area,
                    halfThickness: chipHalfT,
                    paneSize: paneSize,
                    isChip: true,
                    intoVertices: &vertices
                ) {
                    shards.append(s)
                }
            }
        }

        return GlassMesh(vertices: vertices, shards: shards)
    }

    private static func emitExtrudedShard(
        poly: [SIMD2<Float>],
        chamfers: [Float],
        centroid: SIMD2<Float>,
        area: Float,
        halfThickness halfT: Float,
        paneSize: SIMD2<Float>,
        isChip: Bool,
        intoVertices out: inout [GlassVertex]
    ) -> Shard? {
        let n = poly.count
        guard n >= 3 else { return nil }

        let firstVertex = out.count
        let invW = 1.0 / paneSize.x
        let invH = 1.0 / paneSize.y

        @inline(__always)
        func uvOf(_ p: SIMD2<Float>) -> SIMD2<Float> {
            SIMD2<Float>(min(max(p.x * invW, 0), 1), min(max(p.y * invH, 0), 1))
        }

        @inline(__always)
        func localPos(_ p: SIMD2<Float>, _ z: Float) -> SIMD3<Float> {
            SIMD3<Float>(p.x - centroid.x, p.y - centroid.y, z)
        }

        func emitTri(
            _ a: SIMD2<Float>, _ za: Float,
            _ b: SIMD2<Float>, _ zb: Float,
            _ c: SIMD2<Float>, _ zc: Float,
            expectedNormal: SIMD3<Float>,
            edge: Float
        ) {
            let pa = localPos(a, za)
            let pb = localPos(b, zb)
            let pc = localPos(c, zc)
            let rawN = triangleNormalRH(pa, pb, pc)
            let rawLen = simd_length(rawN)
            let nrm = rawLen > 1e-6 ? (rawN / rawLen) : expectedNormal
            let flip = simd_dot(nrm, expectedNormal) < 0

            let finalN = flip ? -nrm : nrm
            let v0 = GlassVertex(position: pa, normal: finalN, uv: uvOf(a), edge: edge, pad: 0)
            let v1 = GlassVertex(position: flip ? pc : pb, normal: finalN, uv: uvOf(flip ? c : b), edge: edge, pad: 0)
            let v2 = GlassVertex(position: flip ? pb : pc, normal: finalN, uv: uvOf(flip ? b : c), edge: edge, pad: 0)
            out.append(v0)
            out.append(v1)
            out.append(v2)
        }

        func emitQuad(
            _ p0: SIMD2<Float>, _ z0: Float,
            _ p1: SIMD2<Float>, _ z1: Float,
            _ p2: SIMD2<Float>, _ z2: Float,
            _ p3: SIMD2<Float>, _ z3: Float,
            edge: Float
        ) {
            let a = localPos(p0, z0)
            let b = localPos(p1, z1)
            let c = localPos(p2, z2)
            let n = triangleNormalRH(a, b, c)
            let len = simd_length(n)
            let flatN = len > 1e-6 ? (n / len) : SIMD3<Float>(0, 0, 1)
            emitTri(p0, z0, p1, z1, p2, z2, expectedNormal: flatN, edge: edge)
            emitTri(p0, z0, p2, z2, p3, z3, expectedNormal: flatN, edge: edge)
        }

        let insetOpt = computeInsetPolygon(poly, chamferDistances: chamfers)
        let hasChamfer = (insetOpt != nil)
        let facePoly = insetOpt ?? poly
        let sideHalfT = hasChamfer ? max(halfT - min(chamfers[0], halfT * 0.45), halfT * 0.55) : halfT

        // 1. Front (+z) and back (-z) faces, triangulated by ear clipping.
        let tris = triangulateEarClip(facePoly)
        let nFront = SIMD3<Float>(0, 0, 1)
        let nBack = SIMD3<Float>(0, 0, -1)
        for (i0, i1, i2) in tris {
            let a = facePoly[i0]
            let b = facePoly[i1]
            let c = facePoly[i2]
            emitTri(a, halfT, b, halfT, c, halfT, expectedNormal: nFront, edge: 0)
            emitTri(a, -halfT, c, -halfT, b, -halfT, expectedNormal: nBack, edge: 0)
        }

        // 2. Broken sides (edge = 1, flat normal per quad).
        for i in 0..<n {
            let p0 = poly[i]
            let p1 = poly[(i + 1) % n]
            let d = p1 - p0
            let len = simd_length(d)
            if len < 1e-5 { continue }
            let out2D = SIMD2<Float>(-d.y / len, d.x / len)
            let outN = SIMD3<Float>(out2D.x, out2D.y, 0)

            let a0 = localPos(p0, sideHalfT)
            let b0 = localPos(p0, -sideHalfT)
            let b1 = localPos(p1, -sideHalfT)
            let a1 = localPos(p1, sideHalfT)
            _ = a0; _ = b0; _ = b1; _ = a1

            emitTri(p0, sideHalfT, p0, -sideHalfT, p1, -sideHalfT, expectedNormal: outN, edge: 1)
            emitTri(p0, sideHalfT, p1, -sideHalfT, p1, sideHalfT, expectedNormal: outN, edge: 1)
        }

        // 3. Irregular chamfer bevels between faces and sides (edge = 1).
        if let inner = insetOpt {
            for i in 0..<n {
                let p0 = poly[i]
                let p1 = poly[(i + 1) % n]
                let q0 = inner[i]
                let q1 = inner[(i + 1) % n]
                let d = p1 - p0
                let len = simd_length(d)
                if len < 1e-5 { continue }
                let out2D = SIMD2<Float>(-d.y / len, d.x / len)

                // Front chamfer: inner[i]->inner[i+1] at +halfT to poly[i]->poly[i+1] at +sideHalfT
                let nFC = simd_normalize(SIMD3<Float>(out2D.x * 0.72, out2D.y * 0.72, 0.69))
                emitTri(q0, halfT, p0, sideHalfT, p1, sideHalfT, expectedNormal: nFC, edge: 1)
                emitTri(q0, halfT, p1, sideHalfT, q1, halfT, expectedNormal: nFC, edge: 1)

                // Back chamfer: poly[i]->poly[i+1] at -sideHalfT to inner[i]->inner[i+1] at -halfT
                let nBC = simd_normalize(SIMD3<Float>(out2D.x * 0.72, out2D.y * 0.72, -0.69))
                emitTri(p0, -sideHalfT, q0, -halfT, q1, -halfT, expectedNormal: nBC, edge: 1)
                emitTri(p0, -sideHalfT, q1, -halfT, p1, -sideHalfT, expectedNormal: nBC, edge: 1)
            }
        }

        let vertexCount = out.count - firstVertex
        guard vertexCount >= 3 else { return nil }
        return Shard(
            firstVertex: firstVertex,
            vertexCount: vertexCount,
            center: SIMD3<Float>(centroid.x, centroid.y, 0),
            area: area,
            isChip: isChip
        )
    }
}

// MARK: - Rigid-Body Physics Simulation

final class ShardSim {
    static let force: Float = 1.326 // how hard the blow is
    private struct Body {
        var pos: SIMD3<Float>
        var vel: SIMD3<Float>
        var rot: simd_quatf
        var omegaBody: SIMD3<Float>
        var mass: Float
        var invMass: Float
        var inertiaBody: simd_float3x3
        var invInertiaBody: simd_float3x3
        var area: Float
        var radius: Float
        var collRadius: Float
        var isChip: Bool
        var visible: Bool

        var releaseTime: Float
        var hangDelay: Float
        var released: Bool
        var impulseApplied: Bool
        var initialImpulse: SIMD3<Float>
        var impulseArm: SIMD3<Float> // relative to rest center

        // Border tipping hinge for large outer plates that hang briefly.
        var hasHinge: Bool
        var hingePoint: SIMD3<Float>
        var hingeRestLever: SIMD3<Float>
        var hingeAxis: SIMD3<Float>
        var hingeAngle: Float
        var hingeAngVel: Float
    }

    private static let fixedDT: Float = 1.0 / 960.0
    private static let ptsPerMeter: Float = 2000.0
    private static let gravityY: Float = 9.81 * 2000.0 // 19620 pts/s^2 downward (+y)
    private static let glassDensity: Float = 2500.0 / (2000.0 * 2000.0 * 2000.0) // kg / pt^3
    private static let airDensity: Float = 1.225 / (2000.0 * 2000.0 * 2000.0)    // kg / pt^3
    private static let crackWaveSpeed: Float = 9000.0 // pts/s
    private static let dragCoeff: Float = 1.28

    private var bodies: [Body] = []
    private(set) var poses: [Pose] = []
    private var simTime: Float = 0
    private let floorY: Float // below the window
    private var accumulator: Float = 0
    private var substepCounter: Int = 0
    private var activeCount: Int = 0

    // Uniform spatial grid scratch storage for cheap sphere-sphere collisions.
    private var gridBuckets: [Int: [Int]] = [:]
    private let gridCellSize: Float = 88.0

    var time: Float { simTime }
    var finished: Bool { activeCount == 0 || simTime > 0.95 }

    /// `floor`: how far down, from the pane's upper edge, a piece is out of sight.
    init(mesh: GlassMesh, size: SIMD2<Float>, hit: SIMD2<Float>, seed: UInt64, floor: Float) {
        floorY = max(floor, size.y + 224)
        var rng = SeededRNG(seed: seed &+ 0x517C_C1B7_2722_0A95)
        let shardCount = mesh.shards.count
        bodies.reserveCapacity(shardCount)
        poses.reserveCapacity(shardCount)

        for shard in mesh.shards {
            let start = shard.firstVertex
            let end = start + shard.vertexCount

            // Recover thickness, bounding radius, and exact 2D area moments from the extruded mesh.
            var zMin: Float = 0
            var zMax: Float = 0
            var maxR2: Float = 0
            var ixx2D: Float = 0
            var iyy2D: Float = 0
            var ixy2D: Float = 0
            var triAreaSum: Float = 0

            var xMin = Float.greatestFiniteMagnitude
            var xMax = -Float.greatestFiniteMagnitude
            var yMin = Float.greatestFiniteMagnitude
            var yMax = -Float.greatestFiniteMagnitude

            if end <= mesh.vertices.count && shard.vertexCount >= 3 {
                var i = start
                while i + 2 < end {
                    let v0 = mesh.vertices[i]
                    let v1 = mesh.vertices[i + 1]
                    let v2 = mesh.vertices[i + 2]

                    for v in [v0, v1, v2] {
                        zMin = min(zMin, v.position.z)
                        zMax = max(zMax, v.position.z)
                        maxR2 = max(maxR2, simd_length_squared(v.position))
                        xMin = min(xMin, shard.center.x + v.position.x)
                        xMax = max(xMax, shard.center.x + v.position.x)
                        yMin = min(yMin, shard.center.y + v.position.y)
                        yMax = max(yMax, shard.center.y + v.position.y)
                    }

                    // Front face triangles (edge == 0, normal.z > 0.5) carry the exact 2D cross-section.
                    if v0.edge < 0.5 && v0.normal.z > 0.5 {
                        let a = SIMD2<Float>(v0.position.x, v0.position.y)
                        let b = SIMD2<Float>(v1.position.x, v1.position.y)
                        let c = SIMD2<Float>(v2.position.x, v2.position.y)
                        let tA = 0.5 * abs(cross2D(b - a, c - a))
                        if tA > 1e-6 {
                            triAreaSum += tA
                            let s6 = tA / 6.0
                            ixx2D += s6 * (a.y * a.y + b.y * b.y + c.y * c.y + a.y * b.y + b.y * c.y + c.y * a.y)
                            iyy2D += s6 * (a.x * a.x + b.x * b.x + c.x * c.x + a.x * b.x + b.x * c.x + c.x * a.x)
                            let s12 = tA / 12.0
                            ixy2D += s12 * (
                                2 * (a.x * a.y + b.x * b.y + c.x * c.y) +
                                a.x * b.y + b.x * a.y +
                                b.x * c.y + c.x * b.y +
                                c.x * a.y + a.x * c.y
                            )
                        }
                    }
                    i += 3
                }
            }

            let thickness = max(zMax - zMin, 1.0)
            let area = max(shard.area, 0.4)
            // If chamfer shrunk the front face area, scale moments proportionally to the full shard outline.
            let momentScale = triAreaSum > 1e-3 ? (area / triAreaSum) : 1.0
            let effIxx2D = max(ixx2D * momentScale * momentScale, area * area * 0.001)
            let effIyy2D = max(iyy2D * momentScale * momentScale, area * area * 0.001)
            let effIxy2D = ixy2D * momentScale * momentScale

            let mass = max(Self.glassDensity * area * thickness, 1e-7)
            let izPart = area * thickness * thickness * thickness / 12.0
            let ixx = max(Self.glassDensity * (thickness * effIxx2D + izPart), mass * 0.5)
            let iyy = max(Self.glassDensity * (thickness * effIyy2D + izPart), mass * 0.5)
            let izz = max(Self.glassDensity * (thickness * (effIxx2D + effIyy2D)), mass * 1.0)
            let ixy = -Self.glassDensity * thickness * effIxy2D

            let I = simd_float3x3(
                SIMD3<Float>(ixx, ixy, 0),
                SIMD3<Float>(ixy, iyy, 0),
                SIMD3<Float>(0,   0,   izz)
            )
            // Guard against degenerate off-diagonal moment making I singular.
            let det2 = ixx * iyy - ixy * ixy
            let invI: simd_float3x3
            if det2 > 1e-18 {
                let invDet = 1.0 / det2
                invI = simd_float3x3(
                    SIMD3<Float>( iyy * invDet, -ixy * invDet, 0),
                    SIMD3<Float>(-ixy * invDet,  ixx * invDet, 0),
                    SIMD3<Float>(0,              0,            1.0 / izz)
                )
            } else {
                invI = simd_float3x3(
                    SIMD3<Float>(1.0 / ixx, 0, 0),
                    SIMD3<Float>(0, 1.0 / iyy, 0),
                    SIMD3<Float>(0, 0, 1.0 / izz)
                )
            }

            let radius = max(sqrtf(maxR2), 1.0)
            let collRadius = min(max(sqrtf(area / Float.pi) * 0.62, 0.7), radius * 0.78)

            // Crack opening wave arrival time from hit point.
            let deltaXY = SIMD2<Float>(shard.center.x - hit.x, shard.center.y - hit.y)
            let dist = simd_length(deltaXY)
            let radialDir2D = dist > 1e-3 ? (deltaXY / dist) : SIMD2<Float>(cosf(rng.range(0, Float.pi * 2)), sinf(rng.range(0, Float.pi * 2)))
            let releaseTime = dist / Self.crackWaveSpeed

            // Large outer plates may hang on up to 0.09 s longer, some tipping about their held border edge.
            let nearLeft = xMin < 2.5
            let nearRight = xMax > size.x - 2.5
            let nearTop = yMin < 2.5
            let nearBottom = yMax > size.y - 2.5
            let touchesBorder = nearLeft || nearRight || nearTop || nearBottom

            var hangDelay: Float = 0
            var hasHinge = false
            var hingePoint = shard.center
            var hingeAxis = SIMD3<Float>(1, 0, 0)

            if !shard.isChip && touchesBorder && area > 2200 {
                let areaFactor = min((area - 2200) / 14_000.0, 1.0)
                hangDelay = rng.range(0.025, 0.09) * (0.45 + 0.55 * areaFactor)
                if rng.bool(0.75) {
                    hasHinge = true
                    if nearTop {
                        hingePoint = SIMD3<Float>(shard.center.x, 0, 0)
                        hingeAxis = SIMD3<Float>(-1, 0, 0) // swings bottom forward (+z)
                    } else if nearLeft {
                        hingePoint = SIMD3<Float>(0, shard.center.y, 0)
                        hingeAxis = SIMD3<Float>(0, 1, 0)  // swings right edge forward (+z)
                    } else if nearRight {
                        hingePoint = SIMD3<Float>(size.x, shard.center.y, 0)
                        hingeAxis = SIMD3<Float>(0, -1, 0)
                    } else {
                        hingePoint = SIMD3<Float>(shard.center.x, size.y, 0)
                        hingeAxis = SIMD3<Float>(1, 0, 0)
                    }
                }
            } else if !shard.isChip && area > 7500 {
                hangDelay = rng.range(0.01, 0.045)
            }

            // Blow from BEHIND the pane towards the viewer (+z) with radial outward spread.
            let normDist = dist / max(simd_length(size) * 0.55, 1.0)
            let distFalloff = 1.0 / (1.0 + normDist * normDist * 2.1)
            let sizeFactor = powf(max(180.0 / max(area, 18.0), 0.03), 0.30)

            let speed: Float
            if shard.isChip {
                speed = min(max(rng.range(2600, 5600) * (0.45 + 0.85 * distFalloff), 1200), 6200)
            } else {
                speed = min(max(3600.0 * distFalloff * sizeFactor * rng.range(0.78, 1.24), 420), 4950)
            }

            let radialWeight = shard.isChip ? rng.range(0.28, 0.65) : rng.range(0.14, 0.42)
            let dir3 = simd_normalize(SIMD3<Float>(
                radialDir2D.x * radialWeight + rng.range(-0.14, 0.14),
                radialDir2D.y * radialWeight + rng.range(-0.16, 0.12),
                rng.range(0.82, 1.0)
            ))
            let impulse = dir3 * (mass * speed * ShardSim.force)

            // Off-centre lever arm biased towards the side facing the impact so spin follows from I^-1 * (r x J).
            let biasDir = -radialDir2D * min(radius * rng.range(0.22, 0.52), 45.0)
            let jitterArm = SIMD2<Float>(rng.range(-1, 1), rng.range(-1, 1)) * min(radius * 0.24, 20.0)
            let arm = SIMD3<Float>(biasDir.x + jitterArm.x, biasDir.y + jitterArm.y, -0.35 * thickness)

            bodies.append(Body(
                pos: shard.center,
                vel: .zero,
                rot: simd_quatf(ix: 0, iy: 0, iz: 0, r: 1),
                omegaBody: .zero,
                mass: mass,
                invMass: 1.0 / mass,
                inertiaBody: I,
                invInertiaBody: invI,
                area: area,
                radius: radius,
                collRadius: collRadius,
                isChip: shard.isChip,
                visible: true,
                releaseTime: releaseTime,
                hangDelay: hangDelay,
                released: false,
                impulseApplied: false,
                initialImpulse: impulse,
                impulseArm: arm,
                hasHinge: hasHinge,
                hingePoint: hingePoint,
                hingeRestLever: shard.center - hingePoint,
                hingeAxis: hingeAxis,
                hingeAngle: 0,
                hingeAngVel: 0
            ))

            poses.append(Pose(position: shard.center, rotation: simd_quatf(ix: 0, iy: 0, iz: 0, r: 1), visible: true))
        }

        activeCount = bodies.count
    }

    func step(_ seconds: Float) {
        guard seconds > 0, !finished else { return }
        // Clamp very large frame hitches to keep simulation responsive.
        let dt = min(seconds, 0.05)
        accumulator += dt

        let h = Self.fixedDT
        while accumulator >= h {
            substep(h)
            accumulator -= h
            simTime += h
            if simTime > 0.95 { break }
        }

        var visibleCounter = 0
        for i in 0..<bodies.count {
            let b = bodies[i]
            if b.visible { visibleCounter += 1 }
            poses[i].position = b.pos
            poses[i].rotation = b.rot
            poses[i].visible = b.visible
        }
        activeCount = visibleCounter
    }

    private func substep(_ dt: Float) {
        substepCounter += 1
        let grav = SIMD3<Float>(0, Self.gravityY, 0)

        for i in 0..<bodies.count {
            if !bodies[i].visible { continue }

            // Wait for the crack opening wave to arrive.
            if simTime < bodies[i].releaseTime { continue }

            // Optional hanging / tipping phase for big border-touching plates.
            if !bodies[i].released {
                let detachTime = bodies[i].releaseTime + bodies[i].hangDelay
                if simTime < detachTime {
                    if bodies[i].hasHinge {
                        // Pivot slightly outward about the held border edge.
                        let lever = bodies[i].pos - bodies[i].hingePoint
                        let torque = simd_dot(simd_cross(lever, grav * bodies[i].mass), bodies[i].hingeAxis)
                        let kickTorque = simd_dot(simd_cross(bodies[i].impulseArm, bodies[i].initialImpulse), bodies[i].hingeAxis) * (0.25 / max(bodies[i].hangDelay, dt))
                        let iAxis = simd_dot(bodies[i].hingeAxis, bodies[i].inertiaBody * bodies[i].hingeAxis)
                        let iHinge = max(iAxis + bodies[i].mass * simd_length_squared(lever), bodies[i].mass * 10.0)
                        bodies[i].hingeAngVel += ((torque + kickTorque) / iHinge) * dt
                        bodies[i].hingeAngle += bodies[i].hingeAngVel * dt

                        let qHinge = simd_quatf(angle: bodies[i].hingeAngle, axis: bodies[i].hingeAxis)
                        bodies[i].rot = simd_normalize(qHinge)
                        bodies[i].pos = bodies[i].hingePoint + simd_act(qHinge, bodies[i].hingeRestLever)
                    }
                    continue
                }

                // Release! Carry over hinge angular velocity if it was tipping, then apply blow impulse.
                bodies[i].released = true
                if bodies[i].hasHinge {
                    let omegaW = bodies[i].hingeAxis * bodies[i].hingeAngVel
                    bodies[i].omegaBody = simd_act(bodies[i].rot.inverse, omegaW)
                    let lever = bodies[i].pos - bodies[i].hingePoint
                    bodies[i].vel = simd_cross(omegaW, lever)
                }

                if !bodies[i].impulseApplied {
                    bodies[i].impulseApplied = true
                    bodies[i].vel += bodies[i].initialImpulse * bodies[i].invMass
                    let tauWorld = simd_cross(bodies[i].impulseArm, bodies[i].initialImpulse)
                    let tauBody = simd_act(bodies[i].rot.inverse, tauWorld)
                    var dOmega = bodies[i].invInertiaBody * tauBody

                    // Keep angular velocity physically coupled yet within high-speed camera visual bounds.
                    let maxOmega: Float = bodies[i].isChip ? 115.0 : 52.0
                    let curLen = simd_length(bodies[i].omegaBody + dOmega)
                    if curLen > maxOmega && curLen > 1e-4 {
                        let scale = maxOmega / curLen
                        dOmega = (bodies[i].omegaBody + dOmega) * scale - bodies[i].omegaBody
                    }
                    bodies[i].omegaBody += dOmega
                }
            }

            // Quadratic air drag depending on face area turned to the motion (plates flutter).
            var acc = grav
            var torqueBody = SIMD3<Float>.zero
            let speed2 = simd_length_squared(bodies[i].vel)
            if speed2 > 1.0 {
                let speed = sqrtf(speed2)
                let vDir = bodies[i].vel / speed
                let faceNormal = simd_act(bodies[i].rot, SIMD3<Float>(0, 0, 1))
                let cosT = abs(simd_dot(vDir, faceNormal))
                let projArea = bodies[i].area * max(cosT, 0.08)
                let dragMag = 0.5 * Self.airDensity * Self.dragCoeff * projArea * speed2
                let dragForce = -vDir * dragMag
                acc += dragForce * bodies[i].invMass

                // Center-of-pressure shift for tilted plates produces subtle aerodynamic flutter.
                if !bodies[i].isChip && bodies[i].area > 400 {
                    let sinT = sqrtf(max(0, 1.0 - cosT * cosT))
                    let tangentWorld = vDir - faceNormal * simd_dot(vDir, faceNormal)
                    let tLen = simd_length(tangentWorld)
                    if tLen > 1e-4 {
                        let cpOffset = (tangentWorld / tLen) * (0.28 * bodies[i].radius * sinT * cosT)
                        let aeroTauWorld = simd_cross(cpOffset, dragForce)
                        torqueBody += simd_act(bodies[i].rot.inverse, aeroTauWorld)
                    }
                }
            }

            // Semi-implicit Euler linear integration.
            bodies[i].vel += acc * dt
            bodies[i].pos += bodies[i].vel * dt

            // Body-space Euler rotational equation with gyroscopic term:
            //   I * d(omega)/dt = tau - omega x (I * omega)
            let w = bodies[i].omegaBody
            let Iw = bodies[i].inertiaBody * w
            let gyro = -simd_cross(w, Iw)
            let dOmega = bodies[i].invInertiaBody * (torqueBody + gyro)
            var nextW = w + dOmega * dt

            // Air damping of the spin, implicit: stable however long and thin a piece is.
            let wLen = simd_length(nextW)
            if wLen > 1e-4 {
                let r = bodies[i].radius
                let rotDrag = 0.5 * Self.airDensity * 1.15 * bodies[i].area * r * r * r * wLen * 0.12
                let iEff = max(simd_dot(nextW, bodies[i].inertiaBody * nextW) / (wLen * wLen), bodies[i].mass * 0.5)
                nextW /= 1 + rotDrag / iEff * dt
            }
            bodies[i].omegaBody = nextW

            // Quaternion integration: q' = 0.5 * q * (omega_b, 0)
            let wb = bodies[i].omegaBody
            let q = bodies[i].rot
            let wq = simd_quatf(ix: wb.x, iy: wb.y, iz: wb.z, r: 0)
            let dq = q * wq
            let nextQ = simd_quatf(
                ix: q.imag.x + 0.5 * dt * dq.imag.x,
                iy: q.imag.y + 0.5 * dt * dq.imag.y,
                iz: q.imag.z + 0.5 * dt * dq.imag.z,
                r:  q.real   + 0.5 * dt * dq.real
            )
            let qLen2 = simd_length_squared(nextQ.vector)
            if qLen2.isFinite && qLen2 > 1e-8 {
                bodies[i].rot = simd_normalize(nextQ)
            }

            // Cull shards wholly below the window or behind camera (z > 1500).
            if bodies[i].pos.y - bodies[i].radius > floorY || bodies[i].pos.z - bodies[i].radius > 1500.0 {
                bodies[i].visible = false
            }
        }

        // Cheap uniform-grid sphere collisions every 4 substeps (240 Hz), non-chip shards only.
        if (substepCounter & 3) == 0 {
            resolveCollisions(restitution: 0.15, friction: 0.25)
        }
    }

    private func resolveCollisions(restitution: Float, friction: Float) {
        gridBuckets.removeAll(keepingCapacity: true)
        let invCell = 1.0 / gridCellSize

        @inline(__always)
        func cellKey(_ cx: Int, _ cy: Int, _ cz: Int) -> Int {
            // Simple spatial hash combining 3 signed grid coordinates.
            var h = cx &* 73_856_093
            h ^= cy &* 19_349_663
            h ^= cz &* 83_492_791
            return h
        }

        for i in 0..<bodies.count {
            let b = bodies[i]
            if !b.visible || !b.released || b.isChip { continue }
            guard abs(b.pos.x) < 1e6, abs(b.pos.y) < 1e6, abs(b.pos.z) < 1e6 else { continue } // also turns away what is not a number
            let cx = Int(floorf(b.pos.x * invCell))
            let cy = Int(floorf(b.pos.y * invCell))
            let cz = Int(floorf(b.pos.z * invCell))
            let key = cellKey(cx, cy, cz)
            gridBuckets[key, default: []].append(i)
        }

        for (_, bucket) in gridBuckets {
            guard bucket.count >= 2 else { continue }
            let c = bucket.count
            for aIdx in 0..<(c - 1) {
                let i = bucket[aIdx]
                for bIdx in (aIdx + 1)..<c {
                    let j = bucket[bIdx]
                    let delta = bodies[j].pos - bodies[i].pos
                    let minDist = bodies[i].collRadius + bodies[j].collRadius
                    let dist2 = simd_length_squared(delta)
                    if dist2 >= minDist * minDist || dist2 < 1e-6 { continue }

                    let dist = sqrtf(dist2)
                    let normal = delta / dist
                    let overlap = minDist - dist

                    let invMassSum = bodies[i].invMass + bodies[j].invMass
                    if invMassSum <= 1e-8 { continue }

                    // Positional separation prevents neighbours from interpenetrating early on.
                    let slop: Float = 0.15
                    let corrMag = max(overlap - slop, 0) * (simTime < 0.12 ? 0.45 : 0.25) / invMassSum
                    let corr = normal * corrMag
                    bodies[i].pos -= corr * bodies[i].invMass
                    bodies[j].pos += corr * bodies[j].invMass

                    let relVel = bodies[j].vel - bodies[i].vel
                    let vn = simd_dot(relVel, normal)
                    if vn >= 0 { continue }

                    let jn = -(1.0 + restitution) * vn / invMassSum
                    let impulseN = normal * jn
                    bodies[i].vel -= impulseN * bodies[i].invMass
                    bodies[j].vel += impulseN * bodies[j].invMass

                    // Tangential friction impulse.
                    let tang = relVel - normal * vn
                    let tLen = simd_length(tang)
                    if tLen > 1e-4 {
                        let tDir = tang / tLen
                        let jtRaw = -tLen / invMassSum
                        let jtMax = friction * jn
                        let jt = min(max(jtRaw, -jtMax), jtMax)
                        let impulseT = tDir * jt
                        bodies[i].vel -= impulseT * bodies[i].invMass
                        bodies[j].vel += impulseT * bodies[j].invMass
                    }
                }
            }
        }
    }
}
