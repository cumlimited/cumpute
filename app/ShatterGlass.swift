// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import Metal
import simd

final class GlassRenderer {
    // MARK: - Public Configuration

    /// Set to true if the background texture's contents change from frame to frame without replacing the texture object.
    var backgroundMoves: Bool = false

    // MARK: - GPU Uniform Layouts

    private struct FrameUniform {
        var windowSize: SIMD2<Float>
        var targetSize: SIMD2<Float>
        var paneOrigin: SIMD2<Float>
        var paneSize: SIMD2<Float>
        var cameraDist: Float
        var thickness: Float
        var nearPlane: Float
        var farPlane: Float
        var time: Float
        var accumWeight: Float
        var manualBackfaceCull: Float
        var hasShadow: Float
    }

    private struct ShardStaticUniform {
        var restCenterFlags: SIMD4<Float>  // xyz = rest center, w = isChip (0 or 1)
        var areaSeed: SIMD4<Float>         // x = area, y = shardSeed (0..2pi), z = shardId, w = 0
    }

    private struct ShardPoseUniform {
        var posMotion: SIMD4<Float>        // xyz = world position, w = motionFactor
        var rotation: SIMD4<Float>         // xyzw unit quaternion
        var motionSpec: SIMD4<Float>       // x = screen px step between poses, y = causticStrength, z = 0, w = 0
    }

    private struct ShardDrawItem {
        var index: Int
        var depth: Float
    }

    // MARK: - Constants

    private static let maxFramesInFlight = 3
    private static let maxPoses = 12
    private static let cameraDistance: Float = 1500.0
    private static let nearPlane: Float = 25.0
    private static let farPlane: Float = 4500.0

    // Deterministic Halton(2, 3) subpixel jitter offsets in [-0.5, 0.5] pixels for up to 12 poses
    private static let haltonJitter: [SIMD2<Float>] = [
        SIMD2<Float>( 0.000000, -0.166667),
        SIMD2<Float>(-0.250000,  0.166667),
        SIMD2<Float>( 0.250000, -0.388889),
        SIMD2<Float>(-0.375000, -0.055556),
        SIMD2<Float>( 0.125000,  0.277778),
        SIMD2<Float>(-0.125000, -0.277778),
        SIMD2<Float>( 0.375000,  0.055556),
        SIMD2<Float>(-0.437500,  0.388889),
        SIMD2<Float>( 0.062500, -0.462963),
        SIMD2<Float>(-0.187500, -0.129630),
        SIMD2<Float>( 0.312500,  0.203704),
        SIMD2<Float>(-0.312500, -0.351852)
    ]

    // MARK: - Metal State

    private let device: MTLDevice
    private let paneSize: SIMD2<Float>
    private let shards: [Shard]
    private let paneThickness: Float
    private let frontFacingWinding: MTLWinding
    private let cullMode: MTLCullMode
    private let manualBackfaceCull: Float

    private let vertexBuffer: MTLBuffer
    private let shardStaticBuffer: MTLBuffer
    private let frameUniformBuffers: [MTLBuffer]
    private let shardPoseBuffers: [MTLBuffer]
    private let poseShardStrideBytes: Int

    private let glassPipeline: MTLRenderPipelineState
    private let accumResetPipeline: MTLRenderPipelineState
    private let compositePipeline: MTLRenderPipelineState
    private let shadowPipeline: MTLRenderPipelineState
    private let causticPipeline: MTLRenderPipelineState
    private let shadowBlurPipeline: MTLRenderPipelineState

    private let glassDepthState: MTLDepthStencilState
    private let depthResetState: MTLDepthStencilState
    private let noDepthState: MTLDepthStencilState
    private let linearMipSampler: MTLSamplerState
    private let linearClampSampler: MTLSamplerState

    // Cached per-resolution textures (memoryless tile attachments + quarter-res shadow buffers + cached bg mips)
    private var cachedTargetSize: (Int, Int) = (0, 0)
    private var cachedBgSize: (Int, Int) = (0, 0)
    private var cachedBgFormat: MTLPixelFormat = .invalid
    private weak var lastBackground: MTLTexture?

    private var bgMipTex: MTLTexture?
    private var tilePoseBaseTex: MTLTexture?
    private var tilePoseAddedTex: MTLTexture?
    private var tileAccumBaseTex: MTLTexture?
    private var tileAccumAddedTex: MTLTexture?
    private var tileDepthTex: MTLTexture?
    private var shadowMaskA: MTLTexture?
    private var shadowMaskB: MTLTexture?

    // Ring index & reusable CPU scratch arrays
    private var ringIndex: Int = 0
    private var sortedShards: [ShardDrawItem]
    private var shardAnyVisible: [Bool]
    private var shardRadii: [Float]

    /// Compiled once for all panes.
    private static var compiled: MTLLibrary?
    private static let compiling = NSLock()
    private static func library(_ device: MTLDevice) -> MTLLibrary? {
        compiling.lock(); defer { compiling.unlock() }
        if compiled == nil { compiled = try? device.makeLibrary(source: metalShaderSource, options: nil) }
        return compiled
    }

    // MARK: - Initialization

    init?(device: MTLDevice, mesh: GlassMesh, paneSize: SIMD2<Float>) {
        self.device = device
        self.paneSize = paneSize
        self.shards = mesh.shards
        self.sortedShards = []
        self.sortedShards.reserveCapacity(mesh.shards.count)
        self.shardAnyVisible = Array(repeating: false, count: mesh.shards.count)
        self.shardRadii = mesh.shards.map { sqrt(max($0.area, 1.0) / Float.pi) }

        // Estimate pane thickness and detect mesh winding order deterministically
        var minFaceZ: Float = .greatestFiniteMagnitude
        var maxFaceZ: Float = -.greatestFiniteMagnitude
        var posWindingCount = 0
        var negWindingCount = 0

        let verts = mesh.vertices
        for v in verts where v.edge < 0.5 {
            if v.position.z < minFaceZ { minFaceZ = v.position.z }
            if v.position.z > maxFaceZ { maxFaceZ = v.position.z }
        }
        if minFaceZ < maxFaceZ {
            let measured = maxFaceZ - minFaceZ
            self.paneThickness = min(max(measured, 2.0), 12.0)
        } else {
            self.paneThickness = 4.0
        }

        let triCount = verts.count / 3
        let step = max(1, triCount / 256)
        var t = 0
        while t < triCount {
            let v0 = verts[t * 3]
            let v1 = verts[t * 3 + 1]
            let v2 = verts[t * 3 + 2]
            let geoN = simd_cross(v1.position - v0.position, v2.position - v0.position)
            let d = simd_dot(geoN, v0.normal)
            if d > 1e-6 {
                posWindingCount += 1
            } else if d < -1e-6 {
                negWindingCount += 1
            }
            t += step
        }

        if posWindingCount > 0 && negWindingCount == 0 {
            self.frontFacingWinding = .clockwise
            self.cullMode = .back
            self.manualBackfaceCull = 0.0
        } else if negWindingCount > 0 && posWindingCount == 0 {
            self.frontFacingWinding = .counterClockwise
            self.cullMode = .back
            self.manualBackfaceCull = 0.0
        } else {
            self.frontFacingWinding = .counterClockwise
            self.cullMode = .none
            self.manualBackfaceCull = 1.0
        }

        // Upload static mesh vertex buffer
        let vertexByteCount = max(verts.count * MemoryLayout<GlassVertex>.stride, MemoryLayout<GlassVertex>.stride)
        guard let vBuf = device.makeBuffer(length: vertexByteCount, options: .storageModeShared) else {
            return nil
        }
        if !verts.isEmpty {
            verts.withUnsafeBytes { raw in
                if let base = raw.baseAddress {
                    memcpy(vBuf.contents(), base, raw.count)
                }
            }
        }
        self.vertexBuffer = vBuf

        // Upload static per-shard metadata once
        let shardCount = max(mesh.shards.count, 1)
        guard let staticBuf = device.makeBuffer(
            length: shardCount * MemoryLayout<ShardStaticUniform>.stride,
            options: .storageModeShared
        ) else {
            return nil
        }
        let staticPtr = staticBuf.contents().bindMemory(to: ShardStaticUniform.self, capacity: shardCount)
        for i in 0..<mesh.shards.count {
            let s = mesh.shards[i]
            let h = Float((i &* 2654435761) & 65535) / 65535.0
            staticPtr[i] = ShardStaticUniform(
                restCenterFlags: SIMD4<Float>(s.center.x, s.center.y, s.center.z, s.isChip ? 1.0 : 0.0),
                areaSeed: SIMD4<Float>(s.area, h * 6.2831853, Float(i), 0.0)
            )
        }
        self.shardStaticBuffer = staticBuf

        // Allocate triple-buffered uniform rings (up to maxPoses = 12)
        let rawPoseBytes = shardCount * MemoryLayout<ShardPoseUniform>.stride
        let alignedPoseBytes = (rawPoseBytes + 255) & ~255
        self.poseShardStrideBytes = alignedPoseBytes

        var fBufs: [MTLBuffer] = []
        var sBufs: [MTLBuffer] = []
        for _ in 0..<Self.maxFramesInFlight {
            guard let fb = device.makeBuffer(length: MemoryLayout<FrameUniform>.stride, options: .storageModeShared),
                  let sb = device.makeBuffer(length: alignedPoseBytes * Self.maxPoses, options: .storageModeShared) else {
                return nil
            }
            fBufs.append(fb)
            sBufs.append(sb)
        }
        self.frameUniformBuffers = fBufs
        self.shardPoseBuffers = sBufs

        guard let library = Self.library(device) else { return nil }

        guard let fnGlassVert = library.makeFunction(name: "glassVertex"),
              let fnGlassFrag = library.makeFunction(name: "glassFragment"),
              let fnResetVert = library.makeFunction(name: "accumResetVertex"),
              let fnResetFrag = library.makeFunction(name: "accumResetFragment"),
              let fnFullVert = library.makeFunction(name: "fullscreenVertex"),
              let fnCompFrag = library.makeFunction(name: "compositeFragment"),
              let fnShadowVert = library.makeFunction(name: "shadowVertex"),
              let fnShadowFrag = library.makeFunction(name: "shadowFragment"),
              let fnCausticVert = library.makeFunction(name: "causticVertex"),
              let fnCausticFrag = library.makeFunction(name: "causticFragment"),
              let fnBlurFrag = library.makeFunction(name: "shadowBlurFragment") else {
            return nil
        }

        // Helper to configure the 5-attachment single-pass tile layout (28 bytes/pixel -> 32x32 tiles on Apple Silicon)
        // color(0): target (bgra8Unorm, 4B)
        // color(1): tilePoseBase (rgba16Float, 8B, memoryless)
        // color(2): tilePoseAdded (rg11b10Float, 4B, memoryless)
        // color(3): tileAccumBase (rgba16Float, 8B, memoryless)
        // color(4): tileAccumAdded (rg11b10Float, 4B, memoryless)
        func configureTileAttachments(_ desc: MTLRenderPipelineDescriptor) {
            desc.rasterSampleCount = 1
            desc.depthAttachmentPixelFormat = .depth32Float
            desc.colorAttachments[0].pixelFormat = .bgra8Unorm
            desc.colorAttachments[1].pixelFormat = .rgba16Float
            desc.colorAttachments[2].pixelFormat = .rg11b10Float
            desc.colorAttachments[3].pixelFormat = .rgba16Float
            desc.colorAttachments[4].pixelFormat = .rg11b10Float
        }

        // 1. Glass shard pipeline (writes color 1 & 2 only)
        let glassDesc = MTLRenderPipelineDescriptor()
        glassDesc.vertexFunction = fnGlassVert
        glassDesc.fragmentFunction = fnGlassFrag
        configureTileAttachments(glassDesc)
        glassDesc.colorAttachments[0].writeMask = []
        glassDesc.colorAttachments[1].writeMask = .all
        glassDesc.colorAttachments[2].writeMask = .all
        glassDesc.colorAttachments[3].writeMask = []
        glassDesc.colorAttachments[4].writeMask = []
        guard let gp = try? device.makeRenderPipelineState(descriptor: glassDesc) else {
            return nil
        }
        self.glassPipeline = gp

        // 2. In-tile accumulate + pose clear + depth reset pipeline (reads & writes color 1..4)
        let resetDesc = MTLRenderPipelineDescriptor()
        resetDesc.vertexFunction = fnResetVert
        resetDesc.fragmentFunction = fnResetFrag
        configureTileAttachments(resetDesc)
        resetDesc.colorAttachments[0].writeMask = []
        resetDesc.colorAttachments[1].writeMask = .all
        resetDesc.colorAttachments[2].writeMask = .all
        resetDesc.colorAttachments[3].writeMask = .all
        resetDesc.colorAttachments[4].writeMask = .all
        guard let rp = try? device.makeRenderPipelineState(descriptor: resetDesc) else {
            return nil
        }
        self.accumResetPipeline = rp

        // 3. Final in-tile composite + HDR tone curve pipeline (reads color 1..4, writes color 0 only)
        let compDesc = MTLRenderPipelineDescriptor()
        compDesc.vertexFunction = fnFullVert
        compDesc.fragmentFunction = fnCompFrag
        configureTileAttachments(compDesc)
        compDesc.colorAttachments[0].writeMask = .all
        compDesc.colorAttachments[1].writeMask = []
        compDesc.colorAttachments[2].writeMask = []
        compDesc.colorAttachments[3].writeMask = []
        compDesc.colorAttachments[4].writeMask = []
        guard let compP = try? device.makeRenderPipelineState(descriptor: compDesc) else {
            return nil
        }
        self.compositePipeline = compP

        // 4. Quarter-res contact shadow pipeline
        let shadowDesc = MTLRenderPipelineDescriptor()
        shadowDesc.vertexFunction = fnShadowVert
        shadowDesc.fragmentFunction = fnShadowFrag
        shadowDesc.colorAttachments[0].pixelFormat = .rgba16Float
        shadowDesc.colorAttachments[0].writeMask = [.red, .blue]
        shadowDesc.colorAttachments[0].isBlendingEnabled = true
        shadowDesc.colorAttachments[0].rgbBlendOperation = .max
        shadowDesc.colorAttachments[0].alphaBlendOperation = .max
        shadowDesc.colorAttachments[0].sourceRGBBlendFactor = .one
        shadowDesc.colorAttachments[0].destinationRGBBlendFactor = .one
        shadowDesc.colorAttachments[0].sourceAlphaBlendFactor = .one
        shadowDesc.colorAttachments[0].destinationAlphaBlendFactor = .one
        guard let sp = try? device.makeRenderPipelineState(descriptor: shadowDesc) else {
            return nil
        }
        self.shadowPipeline = sp

        // 5. Quarter-res caustic pipeline
        let causticDesc = MTLRenderPipelineDescriptor()
        causticDesc.vertexFunction = fnCausticVert
        causticDesc.fragmentFunction = fnCausticFrag
        causticDesc.colorAttachments[0].pixelFormat = .rgba16Float
        causticDesc.colorAttachments[0].writeMask = [.green]
        causticDesc.colorAttachments[0].isBlendingEnabled = true
        causticDesc.colorAttachments[0].rgbBlendOperation = .add
        causticDesc.colorAttachments[0].alphaBlendOperation = .add
        causticDesc.colorAttachments[0].sourceRGBBlendFactor = .one
        causticDesc.colorAttachments[0].destinationRGBBlendFactor = .one
        causticDesc.colorAttachments[0].sourceAlphaBlendFactor = .one
        causticDesc.colorAttachments[0].destinationAlphaBlendFactor = .one
        guard let cp = try? device.makeRenderPipelineState(descriptor: causticDesc) else {
            return nil
        }
        self.causticPipeline = cp

        // 6. Separable shadow/caustic blur pipeline
        let blurDesc = MTLRenderPipelineDescriptor()
        blurDesc.vertexFunction = fnFullVert
        blurDesc.fragmentFunction = fnBlurFrag
        blurDesc.colorAttachments[0].pixelFormat = .rgba16Float
        guard let bp = try? device.makeRenderPipelineState(descriptor: blurDesc) else {
            return nil
        }
        self.shadowBlurPipeline = bp

        // Depth stencil states
        let glassDsDesc = MTLDepthStencilDescriptor()
        glassDsDesc.depthCompareFunction = .lessEqual
        glassDsDesc.isDepthWriteEnabled = true
        guard let gdss = device.makeDepthStencilState(descriptor: glassDsDesc) else {
            return nil
        }
        self.glassDepthState = gdss

        let resetDsDesc = MTLDepthStencilDescriptor()
        resetDsDesc.depthCompareFunction = .always
        resetDsDesc.isDepthWriteEnabled = true
        guard let rdss = device.makeDepthStencilState(descriptor: resetDsDesc) else {
            return nil
        }
        self.depthResetState = rdss

        let noDsDesc = MTLDepthStencilDescriptor()
        noDsDesc.depthCompareFunction = .always
        noDsDesc.isDepthWriteEnabled = false
        guard let ndss = device.makeDepthStencilState(descriptor: noDsDesc) else {
            return nil
        }
        self.noDepthState = ndss

        // Samplers
        let mipSampDesc = MTLSamplerDescriptor()
        mipSampDesc.minFilter = .linear
        mipSampDesc.magFilter = .linear
        mipSampDesc.mipFilter = .linear
        mipSampDesc.sAddressMode = .clampToEdge
        mipSampDesc.tAddressMode = .clampToEdge
        guard let mSamp = device.makeSamplerState(descriptor: mipSampDesc) else {
            return nil
        }
        self.linearMipSampler = mSamp

        let clampSampDesc = MTLSamplerDescriptor()
        clampSampDesc.minFilter = .linear
        clampSampDesc.magFilter = .linear
        clampSampDesc.mipFilter = .notMipmapped
        clampSampDesc.sAddressMode = .clampToEdge
        clampSampDesc.tAddressMode = .clampToEdge
        guard let cSamp = device.makeSamplerState(descriptor: clampSampDesc) else {
            return nil
        }
        self.linearClampSampler = cSamp
    }

    // MARK: - Texture Cache Management

    private func ensureTextures(target: MTLTexture, background: MTLTexture) -> (ok: Bool, bgRecreated: Bool) {
        let tw = target.width
        let th = target.height
        let bw = background.width
        let bh = background.height
        var bgRecreated = false

        if cachedBgSize != (bw, bh) || cachedBgFormat != background.pixelFormat || bgMipTex == nil {
            let maxDim = max(bw, bh)
            let mipLevels = max(1, Int(floor(log2(Double(maxDim)))) + 1)
            let bgDesc = MTLTextureDescriptor.texture2DDescriptor(
                pixelFormat: background.pixelFormat,
                width: bw,
                height: bh,
                mipmapped: true
            )
            bgDesc.mipmapLevelCount = min(mipLevels, 9)
            bgDesc.storageMode = .private
            bgDesc.usage = [.shaderRead]
            guard let tex = device.makeTexture(descriptor: bgDesc) else { return (false, false) }
            bgMipTex = tex
            cachedBgSize = (bw, bh)
            cachedBgFormat = background.pixelFormat
            bgRecreated = true
        }

        if cachedTargetSize != (tw, th) || tilePoseBaseTex == nil {
            let tileBaseDesc = MTLTextureDescriptor.texture2DDescriptor(
                pixelFormat: .rgba16Float,
                width: tw,
                height: th,
                mipmapped: false
            )
            tileBaseDesc.storageMode = .memoryless
            tileBaseDesc.usage = [.renderTarget]

            let tileAddedDesc = MTLTextureDescriptor.texture2DDescriptor(
                pixelFormat: .rg11b10Float,
                width: tw,
                height: th,
                mipmapped: false
            )
            tileAddedDesc.storageMode = .memoryless
            tileAddedDesc.usage = [.renderTarget]

            let tileDepthDesc = MTLTextureDescriptor.texture2DDescriptor(
                pixelFormat: .depth32Float,
                width: tw,
                height: th,
                mipmapped: false
            )
            tileDepthDesc.storageMode = .memoryless
            tileDepthDesc.usage = [.renderTarget]

            let sw = max(tw / 4, 1)
            let sh = max(th / 4, 1)
            let shadowDesc = MTLTextureDescriptor.texture2DDescriptor(
                pixelFormat: .rgba16Float,
                width: sw,
                height: sh,
                mipmapped: false
            )
            shadowDesc.storageMode = .private
            shadowDesc.usage = [.renderTarget, .shaderRead]

            guard let pBase = device.makeTexture(descriptor: tileBaseDesc),
                  let pAdded = device.makeTexture(descriptor: tileAddedDesc),
                  let aBase = device.makeTexture(descriptor: tileBaseDesc),
                  let aAdded = device.makeTexture(descriptor: tileAddedDesc),
                  let depth = device.makeTexture(descriptor: tileDepthDesc),
                  let sA = device.makeTexture(descriptor: shadowDesc),
                  let sB = device.makeTexture(descriptor: shadowDesc) else {
                return (false, false)
            }

            tilePoseBaseTex = pBase
            tilePoseAddedTex = pAdded
            tileAccumBaseTex = aBase
            tileAccumAddedTex = aAdded
            tileDepthTex = depth
            shadowMaskA = sA
            shadowMaskB = sB
            cachedTargetSize = (tw, th)
        }

        return (true, bgRecreated)
    }

    // MARK: - Draw

    func draw(
        _ cb: MTLCommandBuffer,
        to target: MTLTexture,
        background: MTLTexture,
        pane: MTLTexture,
        poses: [[Pose]],
        paneOrigin: SIMD2<Float>,
        windowSize: SIMD2<Float>,
        time: Float
    ) {
        let texStatus = ensureTextures(target: target, background: background)
        guard texStatus.ok,
              let bgMipTex,
              let tilePoseBaseTex,
              let tilePoseAddedTex,
              let tileAccumBaseTex,
              let tileAccumAddedTex,
              let tileDepthTex,
              let shadowMaskA,
              let shadowMaskB else {
            return
        }

        let poseCount = min(poses.count, Self.maxPoses)
        if poseCount == 0 || shards.isEmpty {
            return
        }

        // 1. Copy background and generate mipmaps ONLY when the background texture object changes or backgroundMoves is true
        if texStatus.bgRecreated || backgroundMoves || lastBackground !== background {
            if let blit = cb.makeBlitCommandEncoder() {
                blit.copy(
                    from: background,
                    sourceSlice: 0,
                    sourceLevel: 0,
                    sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0),
                    sourceSize: MTLSize(width: background.width, height: background.height, depth: 1),
                    to: bgMipTex,
                    destinationSlice: 0,
                    destinationLevel: 0,
                    destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0)
                )
                if bgMipTex.mipmapLevelCount > 1 {
                    blit.generateMipmaps(for: bgMipTex)
                }
                blit.endEncoding()
            }
            lastBackground = background
        }

        // 2. Upload per-pose shard uniforms and compute screen-space inter-pose speed for anti-ghosting
        let slot = ringIndex
        ringIndex = (ringIndex + 1) % Self.maxFramesInFlight

        let frameBuf = frameUniformBuffers[slot]
        let shardPoseBuf = shardPoseBuffers[slot]
        let shardBasePtr = shardPoseBuf.contents()

        let shardCount = shards.count
        for i in 0..<shardCount {
            shardAnyVisible[i] = false
        }

        let origin3 = SIMD3<Float>(paneOrigin.x, paneOrigin.y, 0.0)
        let targetW = Float(target.width)
        let targetH = Float(target.height)
        let pxPerPt = targetW / max(windowSize.x, 1.0)
        let shadowPoseIdx = poseCount / 2
        var anyShadow = false
        var anyCaustic = false

        for p in 0..<poseCount {
            let poseSlice = poses[p]
            let count = min(poseSlice.count, shardCount)
            let posePtr = shardBasePtr.advanced(by: p * poseShardStrideBytes)
                .bindMemory(to: ShardPoseUniform.self, capacity: count)

            let pPrev = max(p - 1, 0)
            let pNext = min(p + 1, poseCount - 1)
            let prevSlice = poses[pPrev]
            let nextSlice = poses[pNext]
            let stepDenom = Float(max(pNext - pPrev, 1))
            let isShadowPose = (p == shadowPoseIdx)

            for i in 0..<count {
                let pose = poseSlice[i]
                let shard = shards[i]
                let worldPos = origin3 + pose.position

                if pose.visible && worldPos.z < (Self.cameraDistance - Self.nearPlane) {
                    shardAnyVisible[i] = true
                }

                let qRaw = pose.rotation.vector
                let qLen = simd_length(qRaw)
                let qVec = qLen > 1e-6 ? (qRaw / qLen) : SIMD4<Float>(0, 0, 0, 1)

                let disp = simd_length(pose.position - shard.center)
                let rotAngle = 2.0 * acos(min(abs(qVec.w), 1.0))
                let rawMotion = disp / 2.2 + rotAngle / 0.055
                let motionFactor = min(max(rawMotion, 0.0), 1.0)

                // Screen-space pixel travel between adjacent poses (used to widen/soften specular on fast chips/shards)
                var pxStep: Float = 0.0
                if poseCount > 1 && pose.visible && i < prevSlice.count && i < nextSlice.count {
                    let prevPose = prevSlice[i]
                    let nextPose = nextSlice[i]
                    let dPos = (nextPose.position - prevPose.position) / stepDenom
                    let dist = max(Self.cameraDistance - worldPos.z, Self.nearPlane)
                    let projScale = (Self.cameraDistance / dist) * pxPerPt
                    let linPx = simd_length(SIMD2<Float>(dPos.x, dPos.y)) * projScale

                    let qPrevRaw = prevPose.rotation.vector
                    let qNextRaw = nextPose.rotation.vector
                    let qPrevLen = simd_length(qPrevRaw)
                    let qNextLen = simd_length(qNextRaw)
                    let qP = qPrevLen > 1e-6 ? (qPrevRaw / qPrevLen) : SIMD4<Float>(0, 0, 0, 1)
                    let qN = qNextLen > 1e-6 ? (qNextRaw / qNextLen) : SIMD4<Float>(0, 0, 0, 1)
                    let dAngle = 2.0 * acos(min(abs(simd_dot(qP, qN)), 1.0)) / stepDenom
                    let rotPx = dAngle * shardRadii[i] * projScale * 0.65
                    pxStep = linPx + rotPx
                }

                // Compute shadow/caustic activity once on the middle pose
                var causticStrength: Float = 0.0
                if isShadowPose && pose.visible && worldPos.z < 900.0 {
                    if worldPos.z > 0.25 || motionFactor > 0.01 {
                        anyShadow = true
                    }
                    if !shard.isChip && motionFactor > 0.05 && worldPos.z > 1.5 && worldPos.z < 520.0 {
                        let tiltBell = sin(min(rotAngle * 1.9, .pi))
                        let zFade = exp(-max(worldPos.z, 0.0) * 0.0055)
                        let hash = Float((i &* 2654435761) & 1023) / 1023.0
                        let selector = hash > 0.32 ? (hash - 0.32) / 0.68 : 0.0
                        causticStrength = tiltBell * zFade * selector * motionFactor
                        if causticStrength > 0.005 {
                            anyCaustic = true
                        }
                    }
                }

                posePtr[i] = ShardPoseUniform(
                    posMotion: SIMD4<Float>(worldPos.x, worldPos.y, worldPos.z, motionFactor),
                    rotation: qVec,
                    motionSpec: SIMD4<Float>(pxStep, causticStrength, 0.0, 0.0)
                )
            }
        }

        var frameUniform = FrameUniform(
            windowSize: windowSize,
            targetSize: SIMD2<Float>(targetW, targetH),
            paneOrigin: paneOrigin,
            paneSize: paneSize,
            cameraDist: Self.cameraDistance,
            thickness: paneThickness,
            nearPlane: Self.nearPlane,
            farPlane: Self.farPlane,
            time: time,
            accumWeight: 1.0 / Float(poseCount),
            manualBackfaceCull: manualBackfaceCull,
            hasShadow: anyShadow ? 1.0 : 0.0
        )
        memcpy(frameBuf.contents(), &frameUniform, MemoryLayout<FrameUniform>.stride)

        // 3. Render quarter-res contact shadow & caustic mask ONCE (only when shards have lifted/moved)
        if anyShadow {
            encodeShadowAndCausticPass(
                cb,
                poseIndex: shadowPoseIdx,
                poseSlice: poses[shadowPoseIdx],
                includeCaustics: anyCaustic,
                frameBuf: frameBuf,
                shardPoseBuf: shardPoseBuf,
                shadowMaskA: shadowMaskA,
                shadowMaskB: shadowMaskB
            )
        }

        // 4. Sort visible shards ONCE per frame front-to-back (descending z) for Apple Silicon early-Z rejection
        sortedShards.removeAll(keepingCapacity: true)
        let refSlice = poses[shadowPoseIdx]
        let refCount = min(refSlice.count, shardCount)
        for i in 0..<refCount where shardAnyVisible[i] {
            sortedShards.append(ShardDrawItem(index: i, depth: refSlice[i].position.z))
        }
        sortedShards.sort { a, b in
            if a.depth != b.depth { return a.depth > b.depth }
            return a.index < b.index
        }

        // 5. Single-pass in-tile rendering, subpixel-jittered accumulation, and final composite
        let rpDesc = MTLRenderPassDescriptor()
        rpDesc.colorAttachments[0].texture = target
        rpDesc.colorAttachments[0].loadAction = .dontCare
        rpDesc.colorAttachments[0].storeAction = .store

        rpDesc.colorAttachments[1].texture = tilePoseBaseTex
        rpDesc.colorAttachments[1].loadAction = .clear
        rpDesc.colorAttachments[1].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 0)
        rpDesc.colorAttachments[1].storeAction = .dontCare

        rpDesc.colorAttachments[2].texture = tilePoseAddedTex
        rpDesc.colorAttachments[2].loadAction = .clear
        rpDesc.colorAttachments[2].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 0)
        rpDesc.colorAttachments[2].storeAction = .dontCare

        rpDesc.colorAttachments[3].texture = tileAccumBaseTex
        rpDesc.colorAttachments[3].loadAction = .clear
        rpDesc.colorAttachments[3].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 0)
        rpDesc.colorAttachments[3].storeAction = .dontCare

        rpDesc.colorAttachments[4].texture = tileAccumAddedTex
        rpDesc.colorAttachments[4].loadAction = .clear
        rpDesc.colorAttachments[4].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 0)
        rpDesc.colorAttachments[4].storeAction = .dontCare

        rpDesc.depthAttachment.texture = tileDepthTex
        rpDesc.depthAttachment.loadAction = .clear
        rpDesc.depthAttachment.clearDepth = 1.0
        rpDesc.depthAttachment.storeAction = .dontCare

        if let enc = cb.makeRenderCommandEncoder(descriptor: rpDesc) {
            // Bind resources shared across all poses once
            enc.setFrontFacing(frontFacingWinding)
            enc.setVertexBuffer(vertexBuffer, offset: 0, index: 0)
            enc.setVertexBuffer(frameBuf, offset: 0, index: 1)
            enc.setVertexBuffer(shardStaticBuffer, offset: 0, index: 2)
            enc.setVertexBuffer(shardPoseBuf, offset: 0, index: 3)

            enc.setFragmentBuffer(frameBuf, offset: 0, index: 1)
            enc.setFragmentBuffer(shardStaticBuffer, offset: 0, index: 2)
            enc.setFragmentBuffer(shardPoseBuf, offset: 0, index: 3)
            enc.setFragmentTexture(bgMipTex, index: 0)
            enc.setFragmentTexture(pane, index: 1)
            enc.setFragmentSamplerState(linearMipSampler, index: 0)
            enc.setFragmentSamplerState(linearClampSampler, index: 1)

            let invTargetW = 2.0 / targetW
            let invTargetH = 2.0 / targetH

            for p in 0..<poseCount {
                let poseSlice = poses[p]
                let poseCountLimit = poseSlice.count
                let poseOffset = p * poseShardStrideBytes

                enc.setRenderPipelineState(glassPipeline)
                enc.setDepthStencilState(glassDepthState)
                enc.setCullMode(cullMode)
                enc.setVertexBufferOffset(poseOffset, index: 3)
                enc.setFragmentBufferOffset(poseOffset, index: 3)

                var jitterNDC = SIMD2<Float>(0, 0)
                if poseCount > 1 {
                    let jp = Self.haltonJitter[p]
                    jitterNDC = SIMD2<Float>(jp.x * invTargetW, -jp.y * invTargetH)
                }
                enc.setVertexBytes(&jitterNDC, length: MemoryLayout<SIMD2<Float>>.stride, index: 4)

                for item in sortedShards {
                    let idx = item.index
                    if idx < poseCountLimit && poseSlice[idx].visible {
                        let shard = shards[idx]
                        if shard.vertexCount > 0 {
                            enc.drawPrimitives(
                                type: .triangle,
                                vertexStart: shard.firstVertex,
                                vertexCount: shard.vertexCount,
                                instanceCount: 1,
                                baseInstance: idx
                            )
                        }
                    }
                }

                // Accumulate current pose in tile memory, clear pose buffers, and reset depth for next pose
                if p + 1 < poseCount {
                    enc.setRenderPipelineState(accumResetPipeline)
                    enc.setDepthStencilState(depthResetState)
                    enc.setCullMode(.none)
                    enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
                }
            }

            // Final in-tile composite: folds last pose + accumulated poses + untouched background + shadow/caustic -> target
            enc.setRenderPipelineState(compositePipeline)
            enc.setDepthStencilState(noDepthState)
            enc.setCullMode(.none)
            enc.setFragmentTexture(background, index: 0)
            enc.setFragmentTexture(shadowMaskA, index: 1)
            enc.setFragmentSamplerState(linearClampSampler, index: 0)
            enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)

            enc.endEncoding()
        }
    }

    // MARK: - Shadow & Caustic Passes (Single Pose)

    private func encodeShadowAndCausticPass(
        _ cb: MTLCommandBuffer,
        poseIndex: Int,
        poseSlice: [Pose],
        includeCaustics: Bool,
        frameBuf: MTLBuffer,
        shardPoseBuf: MTLBuffer,
        shadowMaskA: MTLTexture,
        shadowMaskB: MTLTexture
    ) {
        let count = min(poseSlice.count, shards.count)
        let poseOffset = poseIndex * poseShardStrideBytes

        let maskDesc = MTLRenderPassDescriptor()
        maskDesc.colorAttachments[0].texture = shadowMaskA
        maskDesc.colorAttachments[0].loadAction = .clear
        maskDesc.colorAttachments[0].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 0)
        maskDesc.colorAttachments[0].storeAction = .store

        if let enc = cb.makeRenderCommandEncoder(descriptor: maskDesc) {
            enc.setCullMode(.none)
            enc.setVertexBuffer(vertexBuffer, offset: 0, index: 0)
            enc.setVertexBuffer(frameBuf, offset: 0, index: 1)
            enc.setVertexBuffer(shardStaticBuffer, offset: 0, index: 2)
            enc.setVertexBuffer(shardPoseBuf, offset: poseOffset, index: 3)

            enc.setRenderPipelineState(shadowPipeline)
            for i in 0..<count {
                let pose = poseSlice[i]
                let shard = shards[i]
                if pose.visible && shard.vertexCount > 0 && pose.position.z > -10.0 && pose.position.z < 900.0 {
                    enc.drawPrimitives(
                        type: .triangle,
                        vertexStart: shard.firstVertex,
                        vertexCount: shard.vertexCount,
                        instanceCount: 1,
                        baseInstance: i
                    )
                }
            }

            if includeCaustics {
                enc.setRenderPipelineState(causticPipeline)
                for i in 0..<count {
                    let pose = poseSlice[i]
                    let shard = shards[i]
                    if pose.visible && !shard.isChip && shard.vertexCount > 0 && pose.position.z > 1.5 && pose.position.z < 520.0 {
                        enc.drawPrimitives(
                            type: .triangle,
                            vertexStart: shard.firstVertex,
                            vertexCount: shard.vertexCount,
                            instanceCount: 1,
                            baseInstance: i
                        )
                    }
                }
            }
            enc.endEncoding()
        }

        // Separable depth-aware blur: Horizontal (A -> B), Vertical (B -> A)
        var dirH = SIMD2<Float>(1.0 / Float(shadowMaskA.width), 0.0)
        let blurHDesc = MTLRenderPassDescriptor()
        blurHDesc.colorAttachments[0].texture = shadowMaskB
        blurHDesc.colorAttachments[0].loadAction = .dontCare
        blurHDesc.colorAttachments[0].storeAction = .store
        if let enc = cb.makeRenderCommandEncoder(descriptor: blurHDesc) {
            enc.setRenderPipelineState(shadowBlurPipeline)
            enc.setFragmentBytes(&dirH, length: MemoryLayout<SIMD2<Float>>.stride, index: 0)
            enc.setFragmentTexture(shadowMaskA, index: 0)
            enc.setFragmentSamplerState(linearClampSampler, index: 0)
            enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
            enc.endEncoding()
        }

        var dirV = SIMD2<Float>(0.0, 1.0 / Float(shadowMaskA.height))
        let blurVDesc = MTLRenderPassDescriptor()
        blurVDesc.colorAttachments[0].texture = shadowMaskA
        blurVDesc.colorAttachments[0].loadAction = .dontCare
        blurVDesc.colorAttachments[0].storeAction = .store
        if let enc = cb.makeRenderCommandEncoder(descriptor: blurVDesc) {
            enc.setRenderPipelineState(shadowBlurPipeline)
            enc.setFragmentBytes(&dirV, length: MemoryLayout<SIMD2<Float>>.stride, index: 0)
            enc.setFragmentTexture(shadowMaskB, index: 0)
            enc.setFragmentSamplerState(linearClampSampler, index: 0)
            enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
            enc.endEncoding()
        }
    }

    // MARK: - Metal Shaders

    private static let metalShaderSource: String = """
    #include <metal_stdlib>
    using namespace metal;

    struct GlassVertex {
        float3 position;
        float3 normal;
        float2 uv;
        float edge;
        float pad;
    };

    struct FrameUniform {
        float2 windowSize;
        float2 targetSize;
        float2 paneOrigin;
        float2 paneSize;
        float cameraDist;
        float thickness;
        float nearPlane;
        float farPlane;
        float time;
        float accumWeight;
        float manualBackfaceCull;
        float hasShadow;
    };

    struct ShardStaticUniform {
        float4 restCenterFlags; // xyz = rest center, w = isChip
        float4 areaSeed;        // x = area, y = shardSeed, z = shardId, w = 0
    };

    struct ShardPoseUniform {
        float4 posMotion;       // xyz = worldPos, w = motionFactor
        float4 rotation;        // xyzw unit quaternion
        float4 motionSpec;      // x = pxStep, y = causticStrength, z = 0, w = 0
    };

    struct GlassVaryings {
        float4 position [[position]];
        float3 worldPos;
        float3 worldNormal;
        float3 restPos;
        float3 localPos;
        float3 restNormal;
        float2 uv;
        float edge;
        uint shardId [[flat]];
    };

    struct GlassFragOut {
        float4 base [[color(1)]];
        float4 added [[color(2)]];
    };

    struct AccumResetOut {
        float4 poseBase [[color(1)]];
        float4 poseAdded [[color(2)]];
        float4 accumBase [[color(3)]];
        float4 accumAdded [[color(4)]];
    };

    struct ShadowVaryings {
        float4 position [[position]];
        float intensity;
        float normZ;
    };

    struct FullscreenVaryings {
        float4 position [[position]];
        float2 uv;
    };

    // MARK: - Helpers

    inline float3 quatRotate(float4 q, float3 v) {
        float3 t = 2.0 * cross(q.xyz, v);
        return v + q.w * t + cross(q.xyz, t);
    }

    inline float hash31(float3 p) {
        p = fract(p * 0.1031);
        p += dot(p, p.yzx + 33.33);
        return fract((p.x + p.y) * p.z);
    }

    inline float valueNoise(float3 p) {
        float3 i = floor(p);
        float3 f = fract(p);
        f = f * f * (3.0 - 2.0 * f);
        float n000 = hash31(i + float3(0, 0, 0));
        float n100 = hash31(i + float3(1, 0, 0));
        float n010 = hash31(i + float3(0, 1, 0));
        float n110 = hash31(i + float3(1, 1, 0));
        float n001 = hash31(i + float3(0, 0, 1));
        float n101 = hash31(i + float3(1, 0, 1));
        float n011 = hash31(i + float3(0, 1, 1));
        float n111 = hash31(i + float3(1, 1, 1));
        float nx00 = mix(n000, n100, f.x);
        float nx10 = mix(n010, n110, f.x);
        float nx01 = mix(n001, n101, f.x);
        float nx11 = mix(n011, n111, f.x);
        return mix(mix(nx00, nx10, f.y), mix(nx01, nx11, f.y), f.z);
    }

    // Procedural HDR studio environment:
    // Smooth studio wall/ceiling gradients so every glass face shows visible tonal variation,
    // plus a large, crisp-bordered HDR key softbox (above-left) and bright right strip light for realistic white flashes.
    inline float3 sampleStudioEnv(float3 dir, float roughness) {
        float3 d = normalize(dir);

        // Continuous dark-studio tonal gradient (cool upper bounce -> deep mid-room -> faint violet floor)
        float upGrad = saturate(-d.y * 0.5 + 0.5);
        float sideGrad = saturate(d.x * 0.5 + 0.5);
        float3 col = mix(float3(0.014, 0.016, 0.024), float3(0.11, 0.13, 0.17), pow(upGrad, 1.8));
        col += float3(0.045, 0.052, 0.068) * (1.0 - sideGrad) * smoothstep(-0.2, 0.8, -d.y);

        // Subtle cool rim/fill panel on far left so turned faces show sliding gradient edges
        float3 fillN = normalize(float3(-0.84, 0.14, 0.52));
        float fillDot = dot(d, fillN);
        if (fillDot > 0.25) {
            float3 fillR = normalize(cross(float3(0.0, 1.0, 0.0), fillN));
            float3 fillU = normalize(cross(fillN, fillR));
            float fu = dot(d, fillR) / fillDot;
            float fv = dot(d, fillU) / fillDot;
            float fSoft = 0.12 + roughness * 0.35;
            float fmx = 1.0 - smoothstep(0.55 - fSoft, 0.55 + fSoft, abs(fu));
            float fmy = 1.0 - smoothstep(0.75 - fSoft, 0.75 + fSoft, abs(fv));
            col += float3(0.85, 0.96, 1.15) * (fmx * fmy) / (1.0 + roughness * 2.2);
        }

        // Large, bright HDR key softbox above-left with crisp border (drives ~1-in-5 white flashes)
        float3 sbN = normalize(float3(-0.38, -0.52, 0.76));
        float3 sbR = normalize(cross(float3(0.0, 1.0, 0.0), sbN));
        float3 sbU = normalize(cross(sbN, sbR));
        float sbDot = dot(d, sbN);
        if (sbDot > 0.08) {
            float u = dot(d, sbR) / sbDot;
            float v = dot(d, sbU) / sbDot;
            float soft = 0.024 + roughness * 0.34;
            float mx = 1.0 - smoothstep(0.60 - soft, 0.60 + soft, abs(u));
            float my = 1.0 - smoothstep(0.42 - soft, 0.42 + soft, abs(v));
            float diffuser = 1.0 - 0.32 * saturate(u * u * 1.1 + v * v * 1.8);
            col += float3(24.0, 23.4, 22.5) * (mx * my * diffuser) / (1.0 + roughness * 3.8);
        }

        // Crisp vertical strip light on the right (secondary flash & chamfer glints)
        float3 stN = normalize(float3(0.68, -0.10, 0.72));
        float3 stR = normalize(cross(float3(0.0, 1.0, 0.0), stN));
        float3 stU = normalize(cross(stN, stR));
        float stDot = dot(d, stN);
        if (stDot > 0.08) {
            float u = dot(d, stR) / stDot;
            float v = dot(d, stU) / stDot;
            float softU = 0.014 + roughness * 0.20;
            float softV = 0.032 + roughness * 0.26;
            float mx = 1.0 - smoothstep(0.11 - softU, 0.11 + softU, abs(u));
            float my = 1.0 - smoothstep(0.74 - softV, 0.74 + softV, abs(v));
            col += float3(26.0, 26.8, 29.0) * (mx * my) / (1.0 + roughness * 4.5);
        }

        // Dim violet floor bounce (+y is down)
        float floorMask = smoothstep(0.12, 0.85, d.y) * smoothstep(-0.35, 0.55, d.z);
        col += float3(0.16, 0.05, 0.26) * floorMask;

        return col;
    }

    // Tone curve applied ONLY to added HDR light so untouched base stays bit-exact.
    inline float3 applyToneCurveToAdded(float3 base, float3 added) {
        if (added.r <= 1e-6 && added.g <= 1e-6 && added.b <= 1e-6) {
            return base;
        }
        float luma = dot(added, float3(0.2126, 0.7152, 0.0722));
        float desat = saturate((luma - 0.95) * 0.34);
        float3 hdr = mix(added, float3(luma), desat);
        float3 softAdded = 1.0 - exp(-hdr * 0.95);
        return saturate(base + softAdded * (1.0 - base * 0.88));
    }

    // MARK: - Glass Pass

    vertex GlassVaryings glassVertex(
        const device GlassVertex *vertices [[buffer(0)]],
        constant FrameUniform &frame [[buffer(1)]],
        const device ShardStaticUniform *shardStatic [[buffer(2)]],
        const device ShardPoseUniform *shardPose [[buffer(3)]],
        constant float2 &jitterNDC [[buffer(4)]],
        uint vid [[vertex_id]],
        uint sid [[instance_id]]
    ) {
        GlassVertex v = vertices[vid];
        ShardStaticUniform st = shardStatic[sid];
        ShardPoseUniform sp = shardPose[sid];

        float3 rotatedPos = quatRotate(sp.rotation, v.position);
        float3 worldPos = sp.posMotion.xyz + rotatedPos;
        float3 worldNormal = normalize(quatRotate(sp.rotation, v.normal));

        float D = frame.cameraDist;
        float dist = max(D - worldPos.z, 1.0);
        float2 centered = worldPos.xy - frame.windowSize * 0.5;

        float4 clip;
        clip.x = centered.x * (2.0 * D / frame.windowSize.x);
        clip.y = -centered.y * (2.0 * D / frame.windowSize.y);
        clip.z = (frame.farPlane / (frame.farPlane - frame.nearPlane)) * (dist - frame.nearPlane);
        clip.w = dist;

        // Per-pose subpixel jitter for jittered-accumulation antialiasing
        clip.xy += jitterNDC * clip.w;

        GlassVaryings out;
        out.position = clip;
        out.worldPos = worldPos;
        out.worldNormal = worldNormal;
        out.restPos = st.restCenterFlags.xyz + v.position;
        out.localPos = v.position;
        out.restNormal = v.normal;
        out.uv = v.uv;
        out.edge = v.edge;
        out.shardId = sid;
        return out;
    }

    fragment GlassFragOut glassFragment(
        GlassVaryings in [[stage_in]],
        constant FrameUniform &frame [[buffer(1)]],
        const device ShardStaticUniform *shardStatic [[buffer(2)]],
        const device ShardPoseUniform *shardPose [[buffer(3)]],
        texture2d<float> bgMipTex [[texture(0)]],
        texture2d<float> paneTex [[texture(1)]],
        sampler mipSampler [[sampler(0)]],
        sampler clampSampler [[sampler(1)]]
    ) {
        ShardStaticUniform st = shardStatic[in.shardId];
        ShardPoseUniform sp = shardPose[in.shardId];

        float3 camPos = float3(frame.windowSize * 0.5, frame.cameraDist);
        float3 I = normalize(in.worldPos - camPos);
        float3 V = -I;
        float3 N = normalize(in.worldNormal);

        if (frame.manualBackfaceCull > 0.5 && dot(N, V) <= 0.0) {
            discard_fragment();
        }

        float isChip = st.restCenterFlags.w;
        float area = st.areaSeed.x;
        float shardSeed = st.areaSeed.y;
        float motion = sp.posMotion.w;
        float pxStep = sp.motionSpec.x;
        float edgeMask = saturate(in.edge);
        bool isFrontFace = (in.restNormal.z > 0.0) && (edgeMask < 0.5);

        // Exact match at rest away from cracks (use unjittered screen coordinate so jitter never softens the rest pane)
        if (isFrontFace && isChip < 0.5 && motion < 1e-4) {
            float2 winPos = in.position.xy * (frame.windowSize / frame.targetSize);
            float2 exactUV = clamp((winPos - frame.paneOrigin) / frame.paneSize, 0.0, 1.0);
            GlassFragOut out;
            out.base = float4(paneTex.sample(clampSampler, exactUV).rgb, 1.0);
            out.added = float4(0.0);
            return out;
        }

        float3 upRef = abs(N.z) < 0.9 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
        float3 T = normalize(cross(upRef, N));
        float3 B = cross(N, T);
        float rippleShade = 0.5;

        if (edgeMask > 0.5) {
            // Conchoidal fracture ripples on broken edges & chamfers
            float2 waveDir = float2(cos(shardSeed), sin(shardSeed));
            float arcCoord = dot(in.restPos.xy, waveDir) * 0.34;
            float zCoord = in.restPos.z * 1.65;
            float nLow = valueNoise(in.restPos * 0.14 + shardSeed);

            float ripple1 = sin(arcCoord + sin(zCoord) * 1.15 + nLow * 3.8);
            float ripple2 = cos(arcCoord * 2.3 - zCoord * 1.4 + nLow * 5.2) * 0.45;
            float dU = (ripple1 + ripple2) * 0.11;
            float dV = (cos(zCoord * 2.1 + arcCoord * 0.5) * 0.7 + (nLow - 0.5) * 0.9) * 0.09;
            N = normalize(N + (T * dU + B * dV) * edgeMask);
            rippleShade = saturate(0.5 + ripple1 * 0.38 + (nLow - 0.5) * 0.35);
        } else if (isChip < 0.5) {
            // Subtle large-scale annealed glass waviness + gentle bow so reflections form sliding gradients across every face
            float2 pWave = in.restPos.xy * 0.015;
            float wx = sin(pWave.x * 1.1 + pWave.y * 0.65 + shardSeed) * 0.052
                     + cos(pWave.y * 1.65 - pWave.x * 0.45) * 0.026
                     + in.localPos.x * 0.00075;
            float wy = cos(pWave.y * 1.15 - pWave.x * 0.70 + shardSeed * 1.3) * 0.052
                     + sin(pWave.x * 1.55 + pWave.y * 0.40) * 0.026
                     + in.localPos.y * 0.00075;
            float waveAmt = isFrontFace ? motion : 1.0;
            N = normalize(N + (T * wx + B * wy) * waveAmt);
        }

        if (dot(N, V) < 0.0) {
            N = -N;
        }
        float NdotV = max(dot(N, V), 0.001);

        // Refraction through glass (n = 1.52) onto z = 0 window plane
        const float invIOR = 1.0 / 1.52;
        float3 T1 = refract(I, N, invIOR);
        if (length(T1) < 1e-4) {
            T1 = I;
        }

        float slabDepth = frame.thickness * (edgeMask > 0.5 ? 2.2 : 2.6) / max(abs(dot(T1, N)), 0.25);
        float3 exitPos = in.worldPos + T1 * slabDepth;
        float bendMix = edgeMask > 0.5 ? 0.92 : (isChip > 0.5 ? 0.55 : 0.40);
        float3 T_out = normalize(mix(I, T1, bendMix));

        float tPlane = exitPos.z > 0.0 ? (-exitPos.z / min(T_out.z, -0.18)) : 0.0;
        tPlane = min(tPlane, 2200.0);
        float2 hitXY = exitPos.xy + T_out.xy * tPlane;

        float2 unrefractedXY = camPos.xy + I.xy * (-camPos.z / min(I.z, -0.10));
        float2 baseUV = unrefractedXY / frame.windowSize;
        float2 refractDelta = (hitXY - unrefractedXY) / frame.windowSize;

        // Chromatic dispersion at grazing angles & broken edges (skip 3-tap fetch when dispersion is tiny)
        float grazing = pow(1.0 - NdotV, 2.0);
        float disp = (0.012 + 0.036 * grazing + 0.055 * edgeMask) * max(motion, edgeMask);
        float frostMip = (edgeMask > 0.5 || isChip > 0.5) ? 0.15 : (isFrontFace ? 1.8 : 1.35);

        float3 refractedRGB;
        if (disp > 0.012) {
            float2 uvR = clamp(baseUV + refractDelta * (1.0 - disp * 1.45), 0.001, 0.999);
            float2 uvG = clamp(baseUV + refractDelta, 0.001, 0.999);
            float2 uvB = clamp(baseUV + refractDelta * (1.0 + disp * 1.65), 0.001, 0.999);
            refractedRGB.r = bgMipTex.sample(mipSampler, uvR, level(frostMip)).r;
            refractedRGB.g = bgMipTex.sample(mipSampler, uvG, level(frostMip)).g;
            refractedRGB.b = bgMipTex.sample(mipSampler, uvB, level(frostMip)).b;
        } else {
            float2 uvG = clamp(baseUV + refractDelta, 0.001, 0.999);
            refractedRGB = bgMipTex.sample(mipSampler, uvG, level(frostMip)).rgb;
        }

        float3 paneRGB = paneTex.sample(clampSampler, in.uv).rgb;

        // Two-surface glass Fresnel (realistic ~8% normal reflectance, rising sharply at grazing angles)
        float F1 = 0.0426 + 0.9574 * pow(1.0 - NdotV, 5.0);
        float Fglass = min((2.0 * F1) / (1.0 + F1), 1.0);
        float3 R = reflect(I, N);

        // Anti-ghosting for fast surfaces (> ~3 px between poses): widen highlight & soften peak specular
        float speedBlur = saturate((pxStep - 2.6) / 9.0);
        float speedRoughAdd = speedBlur * 0.36;
        float speedSpecAtten = 1.0 / (1.0 + max(pxStep - 2.8, 0.0) * 0.14);

        float3 baseColor;
        float3 addedLight = float3(0.0);

        if (edgeMask > 0.5) {
            // Broken side & chamfer: mostly clear refracted glass, deep bottle green along long paths,
            // near-black TIR/shadowed zones, and thin crisp white glints on parts of the chamfer only.
            float chamferMask = smoothstep(0.24, 0.62, abs(in.restNormal.z));
            float span = clamp(sqrt(max(area, 4.0)) * 0.85, 8.0, 95.0);
            float pathLen = mix(mix(14.0, span, 1.0 - NdotV * 0.72), 5.0, chamferMask);

            // Deep bottle-green Beer-Lambert absorption (high R & B absorption, lower G)
            float3 transmittance = exp(-float3(0.048, 0.016, 0.038) * pathLen);

            // Darken grazing/trapped-light fracture sides so broken edges go near-black in places
            float sideDark = mix(smoothstep(0.14, 0.62, NdotV) * (0.22 + 0.78 * rippleShade), 0.90, chamferMask);
            float3 glassEdgeBase = refractedRGB * transmittance * sideDark;

            // Crisp white glint on parts of the chamfer that catch studio light; subtle dark sheen on broken sides
            float3 envSharp = sampleStudioEnv(R, 0.014 + speedRoughAdd);
            float chamferGlintGate = smoothstep(0.32, 0.82, rippleShade) * chamferMask;
            float sideSpecWeight = mix(0.09, 0.85 * chamferGlintGate + 0.15 * chamferMask, chamferMask);
            float3 glassEdgeAdded = envSharp * (F1 * sideSpecWeight * 1.15) * speedSpecAtten;

            // At t = 0 / early fracture (motion near 0), vary crack visibility so some are almost invisible and some catch light
            if (motion < 0.25) {
                float2 n2 = normalize(in.restNormal.xy + float2(1e-4, 0.0));
                float catchA = saturate(dot(n2, normalize(float2(-0.55, -0.65))) * 0.5 + 0.5);
                float catchB = saturate(dot(n2, normalize(float2( 0.85, -0.10))) * 0.5 + 0.5);
                float along = valueNoise(float3(in.restPos.xy * 0.032, shardSeed));
                float crackVar = smoothstep(0.24, 0.86, max(catchA * 0.85, catchB * 0.75) * 0.65 + along * 0.55);
                float reveal = mix(crackVar, 1.0, smoothstep(0.0, 0.22, motion));

                float2 winPos = in.position.xy * (frame.windowSize / frame.targetSize);
                float2 exactUV = clamp((winPos - frame.paneOrigin) / frame.paneSize, 0.0, 1.0);
                float3 restPane = paneTex.sample(clampSampler, exactUV).rgb;

                baseColor = mix(restPane, glassEdgeBase, reveal);
                addedLight = glassEdgeAdded * (reveal * reveal);
            } else {
                baseColor = glassEdgeBase;
                addedLight = glassEdgeAdded;
            }
        } else if (isChip > 0.5) {
            // Tiny splinters/crumbs: crystal clear refracted glass, widened specular when streaking fast
            float3 glassTint = float3(0.88, 0.94, 0.92);
            baseColor = mix(refractedRGB * glassTint, paneRGB * 0.75, 0.08);
            float3 env = sampleStudioEnv(R, 0.025 + speedRoughAdd);
            addedLight = env * (Fglass * 0.95 + 0.015) * speedSpecAtten;
        } else if (isFrontFace) {
            // Frosted front face: exact at rest, transitions to translucent glass with crisp softbox reflections as it turns
            float turn = 1.0 - NdotV;
            float transmit = motion * (0.28 + 0.46 * smoothstep(0.05, 0.75, turn));
            float3 coolGlass = refractedRGB * float3(0.84, 0.90, 0.91);
            baseColor = mix(paneRGB, coolGlass, transmit);

            float3 env = sampleStudioEnv(R, 0.045 + speedRoughAdd);
            addedLight = env * (Fglass * 1.15) * motion * speedSpecAtten;
        } else {
            // Back face: real glass (75-85% slightly darkened cooler refraction + faint coating trace + varying reflection)
            float refrWeight = mix(0.76, 0.85, 1.0 - NdotV);
            float3 coolRefract = refractedRGB * float3(0.76, 0.82, 0.85);
            float3 faintCoating = paneRGB * float3(0.68, 0.74, 0.78);
            baseColor = mix(faintCoating, coolRefract, refrWeight);

            float3 env = sampleStudioEnv(R, 0.022 + speedRoughAdd);
            addedLight = env * (Fglass * 1.25) * speedSpecAtten;
        }

        GlassFragOut out;
        out.base = float4(baseColor, 1.0);
        out.added = float4(max(addedLight, float3(0.0)), 1.0);
        return out;
    }

    // MARK: - In-Tile Accumulate + Depth Reset & Composite Shaders

    vertex float4 accumResetVertex(uint vid [[vertex_id]]) {
        float2 pos[3] = {
            float2(-1.0, -1.0),
            float2( 3.0, -1.0),
            float2(-1.0,  3.0)
        };
        // z = 1.0, w = 1.0 resets depth buffer to 1.0 across the tile
        return float4(pos[vid], 1.0, 1.0);
    }

    fragment AccumResetOut accumResetFragment(
        constant FrameUniform &frame [[buffer(1)]],
        float4 poseBase [[color(1)]],
        float4 poseAdded [[color(2)]],
        float4 accumBase [[color(3)]],
        float4 accumAdded [[color(4)]]
    ) {
        float w = frame.accumWeight;
        AccumResetOut out;
        out.poseBase = float4(0.0);
        out.poseAdded = float4(0.0);
        out.accumBase = accumBase + poseBase * w;
        out.accumAdded = accumAdded + poseAdded * w;
        return out;
    }

    vertex FullscreenVaryings fullscreenVertex(uint vid [[vertex_id]]) {
        float2 pos[3] = {
            float2(-1.0, -1.0),
            float2( 3.0, -1.0),
            float2(-1.0,  3.0)
        };
        FullscreenVaryings out;
        out.position = float4(pos[vid], 0.0, 1.0);
        out.uv = float2((pos[vid].x + 1.0) * 0.5, (1.0 - pos[vid].y) * 0.5);
        return out;
    }

    inline float3 encoded(float3 c) {
        return select(1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055, c * 12.92, c <= 0.0031308);
    }

    fragment float4 compositeFragment(
        FullscreenVaryings in [[stage_in]],
        constant FrameUniform &frame [[buffer(1)]],
        float4 poseBase [[color(1)]],
        float4 poseAdded [[color(2)]],
        float4 accumBase [[color(3)]],
        float4 accumAdded [[color(4)]],
        texture2d<float> bgTex [[texture(0)]],
        texture2d<float> shadowMask [[texture(1)]],
        sampler clampSampler [[sampler(0)]]
    ) {
        float w = frame.accumWeight;
        float4 gBase = accumBase + poseBase * w;
        float3 gAdded = accumAdded.rgb + poseAdded.rgb * w;

        float3 bg = bgTex.sample(clampSampler, in.uv).rgb;
        float shadow = 0.0;
        float caustic = 0.0;
        if (frame.hasShadow > 0.5) {
            float4 sc = shadowMask.sample(clampSampler, in.uv);
            shadow = saturate(sc.r);
            caustic = max(sc.g, 0.0);
        }

        float3 bgShadowed = bg * (1.0 - shadow * 0.58);
        float cov = saturate(gBase.a);
        float3 base = gBase.rgb + bgShadowed * (1.0 - cov);
        float3 causticLight = float3(0.94, 1.0, 0.98) * (caustic * 0.42) * (1.0 - cov);
        float3 added = gAdded + causticLight;

        // The layer lies over the window, which the window server blends as it is stored (sRGB): only what differs from the window is
        // given, with as much of the window let through as neither glass nor shadow takes away.
        float3 finalRGB = applyToneCurveToAdded(base, added);
        float through = (1.0 - cov) * pow(1.0 - shadow * 0.58, 1.0 / 2.2);
        // Light that is added covers a little too: a colour brighter than its cover would be cut off on the way to the screen.
        float3 lit = saturate(encoded(finalRGB)), dark = saturate(encoded(bg));
        float3 most = select(float3(1.0), (1.0 - lit) / max(1.0 - dark, 1e-5), lit > dark);
        through = min(through, min(most.r, min(most.g, most.b)));
        return float4(max(lit - dark * through, 0.0), 1.0 - through);
    }

    // MARK: - Quarter-Res Contact Shadow & Caustic Shaders

    vertex ShadowVaryings shadowVertex(
        const device GlassVertex *vertices [[buffer(0)]],
        constant FrameUniform &frame [[buffer(1)]],
        const device ShardStaticUniform *shardStatic [[buffer(2)]],
        const device ShardPoseUniform *shardPose [[buffer(3)]],
        uint vid [[vertex_id]],
        uint sid [[instance_id]]
    ) {
        GlassVertex v = vertices[vid];
        ShardStaticUniform st = shardStatic[sid];
        ShardPoseUniform sp = shardPose[sid];

        float3 worldPos = sp.posMotion.xyz + quatRotate(sp.rotation, v.position);
        float z = max(worldPos.z, 0.0);

        float2 shadowXY = worldPos.xy + float2(0.32, 0.42) * z;
        float2 ndc;
        ndc.x = (shadowXY.x / frame.windowSize.x) * 2.0 - 1.0;
        ndc.y = 1.0 - (shadowXY.y / frame.windowSize.y) * 2.0;

        float motion = sp.posMotion.w;
        float isChip = st.restCenterFlags.w;
        float lift = smoothstep(0.0, 5.0, z + motion * 4.0);
        float zFade = exp(-z * 0.0052);
        float opacity = 0.48 * lift * zFade * (isChip > 0.5 ? 0.25 : 1.0);

        ShadowVaryings out;
        out.position = float4(ndc, 0.0, 1.0);
        out.intensity = opacity;
        out.normZ = saturate(z / 340.0);
        return out;
    }

    fragment float4 shadowFragment(ShadowVaryings in [[stage_in]]) {
        return float4(in.intensity, 0.0, in.normZ, 0.0);
    }

    vertex ShadowVaryings causticVertex(
        const device GlassVertex *vertices [[buffer(0)]],
        constant FrameUniform &frame [[buffer(1)]],
        const device ShardStaticUniform *shardStatic [[buffer(2)]],
        const device ShardPoseUniform *shardPose [[buffer(3)]],
        uint vid [[vertex_id]],
        uint sid [[instance_id]]
    ) {
        GlassVertex v = vertices[vid];
        ShardPoseUniform sp = shardPose[sid];

        float3 worldPos = sp.posMotion.xyz + quatRotate(sp.rotation, v.position);
        float3 shardN = normalize(quatRotate(sp.rotation, float3(0.0, 0.0, 1.0)));
        float z = max(worldPos.z, 0.0);

        float2 causticXY = worldPos.xy + (float2(0.32, 0.42) + shardN.xy * 0.58) * (z + 18.0);
        float2 ndc;
        ndc.x = (causticXY.x / frame.windowSize.x) * 2.0 - 1.0;
        ndc.y = 1.0 - (causticXY.y / frame.windowSize.y) * 2.0;

        ShadowVaryings out;
        out.position = float4(ndc, 0.0, 1.0);
        out.intensity = sp.motionSpec.y * 0.38;
        out.normZ = saturate(z / 340.0);
        return out;
    }

    fragment float4 causticFragment(ShadowVaryings in [[stage_in]]) {
        return float4(0.0, in.intensity, 0.0, 0.0);
    }

    fragment float4 shadowBlurFragment(
        FullscreenVaryings in [[stage_in]],
        constant float2 &dir [[buffer(0)]],
        texture2d<float> srcTex [[texture(0)]],
        sampler clampSampler [[sampler(0)]]
    ) {
        float4 center = srcTex.sample(clampSampler, in.uv);
        float radius = mix(1.2, 4.6, center.b);
        const float weights[5] = { 0.227027, 0.194595, 0.121622, 0.054054, 0.016216 };

        float4 sum = center * weights[0];
        for (int i = 1; i <= 4; ++i) {
            float2 off = dir * (float(i) * radius);
            sum += srcTex.sample(clampSampler, in.uv + off) * weights[i];
            sum += srcTex.sample(clampSampler, in.uv - off) * weights[i];
        }
        return sum;
    }
    """
}
