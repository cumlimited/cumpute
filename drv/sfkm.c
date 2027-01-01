// SPDX-License-Identifier: GPL-3.0-only
// Windows graphics driver for Superfast, the kernel's half (WDDM 1.2): memory, queues, fences and the screen. The drawing itself is done by
// the Mac (src/render.m), which gets the commands that the user's half (sfum.c) writes.
#define SF_FULL
#include "sfdisp.c"
#ifdef TRACING
#define TRACE(n) say("> " n "\n")
#else
#define TRACE(n) ((void)0)
#endif

#ifdef SF_WIN7 // each is one contiguous piece of memory, which a small or 32-bit machine runs out of
enum { DMA = 256 << 10 };
#else
enum { DMA = 1 << 20 }; // games fill megabytes of buffers each frame
#endif
enum { REFS = 1024, LOCAL = 1, APERTURE = 2, SCREEN = 3 };
typedef struct { SfAlloc a; } KAlloc;
#ifdef SF_WIN7 // without MultiEngineAware there is no create_context: rendering is handed the device, so it starts like a KContext
typedef struct { Dev *d; ULONG num; HANDLE rt; } KDevice;
#else
typedef struct { HANDLE rt; Dev *d; } KDevice;
#endif
typedef struct { Dev *d; ULONG num; } KContext;

/* ---- the ring ---- */
static void push(Dev *d, const SfEntry *e) {
    KIRQL q;
    KeAcquireSpinLock(&d->lock, &q);
    SfShared *s = d->sh;
    if (s) {
        while (s->head - s->tail >= SF_RING)
            _mm_pause();
        RtlCopyMemory(&s->e[s->head % SF_RING], e, sizeof *e);
        KeMemoryBarrier();
        s->head++;
        wr(d, SFR_DOORBELL, 1);
    }
    KeReleaseSpinLock(&d->lock, q);
}
static BOOLEAN gpu_start(Dev *d) {
    PHYSICAL_ADDRESS lo = {0}, hi, al = {0};
    hi.QuadPart = -1;
    if (rd(d, SFR_VERSION) != SF_VERSION)
        return FALSE;
    d->sh = MmAllocateContiguousMemorySpecifyCache(sizeof *d->sh, lo, hi, al, MmCached);
    if (!d->sh)
        return FALSE;
    RtlZeroMemory(d->sh, sizeof *d->sh);
    KeInitializeSpinLock(&d->lock);
    d->fence = d->preempt = d->vsyncs = d->shown = 0;
    PHYSICAL_ADDRESS p = MmGetPhysicalAddress(d->sh);
    wr(d, SFR_RING_LO, p.LowPart), wr(d, SFR_RING_HI, (ULONG)p.HighPart);
    wr(d, SFR_VERSION, d->fbsize >= 0x8000000u ? 2 : 1); // before R_CHANGES is read, which lets the Mac choose a size
    return TRUE;
}
static void gpu_stop(Dev *d) {
    if (!d->sh)
        return;
    wr(d, SFR_RING_LO, 0), wr(d, SFR_RING_HI, 0);
    MmFreeContiguousMemory(d->sh);
    d->sh = 0;
}

/* ---- interrupts ---- */
static void tell(Dev *d, DXGKARGCB_NOTIFY_INTERRUPT_DATA *n) { d->dx.DxgkCbNotifyInterrupt(d->dx.DeviceHandle, n); }
static void completed(Dev *d, ULONG f) {
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n;
    if (f == d->fence)
        return;
    d->fence = f;
    RtlZeroMemory(&n, sizeof n);
    n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    n.DmaCompleted.SubmissionFenceId = f;
    tell(d, &n);
}
static BOOLEAN isr(IN_CONST_PVOID ctx, IN_ULONG msg) {
    Dev *d = (Dev *)ctx;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n;
    if (!d->started || !d->sh)
        return FALSE;
    ULONG p = d->sh->preempt, v;
    KeMemoryBarrier();
    if (p != d->preempt) {
        ULONG last = d->sh->preempt_last;
        completed(d, last);
        d->preempt = p;
        RtlZeroMemory(&n, sizeof n);
        n.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
        n.DmaPreempted.PreemptionFenceId = p;
        n.DmaPreempted.LastCompletedFenceId = last;
        tell(d, &n);
    }
    completed(d, d->sh->fence);
    v = d->sh->vsync;
    if (v != d->vsyncs) {
        d->vsyncs = v;
        if (d->vsync) {
            RtlZeroMemory(&n, sizeof n);
            n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
            n.CrtcVsync.VidPnTargetId = 0;
            n.CrtcVsync.PhysicalAddress = d->address;
            n.CrtcVsync.PhysicalAdapterMask = 1;
            tell(d, &n);
        }
    }
    v = rd(d, R_CHANGES);
    if (v != d->changes)
        d->changes = v, InterlockedExchange(&d->replug, 1);
    d->dx.DxgkCbQueueDpc(d->dx.DeviceHandle);
    return TRUE;
}
static void dpc(IN_CONST_PVOID ctx) {
    Dev *d = (Dev *)ctx;
    if (InterlockedExchange(&d->replug, 0)) {
        DXGK_CHILD_STATUS c;
        RtlZeroMemory(&c, sizeof c);
        c.Type = StatusConnection, c.ChildUid = 0, c.HotPlug.Connected = FALSE;
        d->dx.DxgkCbIndicateChildStatus(d->dx.DeviceHandle, &c);
        c.HotPlug.Connected = TRUE;
        d->dx.DxgkCbIndicateChildStatus(d->dx.DeviceHandle, &c);
    }
    d->dx.DxgkCbNotifyDpc(d->dx.DeviceHandle);
}
static NTSTATUS control_interrupt(IN_CONST_HANDLE h, IN_CONST_DXGK_INTERRUPT_TYPE t, IN_BOOLEAN on) { TRACE("control_interrupt");
    Dev *d = (Dev *)h;
    say("sfkm: interrupt %d %d\n", t, on);
    if (t != DXGK_INTERRUPT_CRTC_VSYNC)
        return STATUS_NOT_SUPPORTED;
    d->vsync = on;
    wr(d, R_VSYNC, on);
    return STATUS_SUCCESS;
}

/* ---- what this can do ---- */
static NTSTATUS caps(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_QUERYADAPTERINFO a) {
    Dev *d = (Dev *)h;
    say("sfkm: asked about %d, %d bytes\n", a->Type, a->OutputDataSize);
    switch (a->Type) {
    case DXGKQAITYPE_UMDRIVERPRIVATE:
        if (a->OutputDataSize < 4)
            return STATUS_BUFFER_TOO_SMALL;
        *(ULONG *)a->pOutputData = SF_VERSION | rd(d, SFR_FEATURES) << 8;
        return STATUS_SUCCESS;
    case DXGKQAITYPE_DRIVERCAPS: {
        DXGK_DRIVERCAPS *c = a->pOutputData;
        say("sfkm: caps are %d bytes\n", (int)sizeof *c);
        if (a->OutputDataSize < sizeof *c)
            return STATUS_BUFFER_TOO_SMALL;
        RtlZeroMemory(c, sizeof *c);
#ifdef SF_VISTA // has no such field
#elif defined SF_WIN7
        c->WDDMVersion = DXGKDDI_WDDMv1; // the only one Windows 7 knows
#else
        c->WDDMVersion = DXGKDDI_WDDMv1_2;
#endif
        c->HighestAcceptableAddress.QuadPart = -1;
        c->MaxAllocationListSlotId = REFS;
        c->ApertureSegmentCommitLimit = (SIZE_T)SF_APERTURE_SIZE;
        c->MaxPointerWidth = c->MaxPointerHeight = CURSOR_MAX;
        c->PointerCaps.Color = 1;
#ifdef SF_WIN7
        c->PointerCaps.Monochrome = 1; // Windows 7 wants it; such shapes are refused and Windows draws them itself
#endif
#if defined SF_WIN7 && !defined SF_VISTA // with this and RenderKm, Windows 7 calls the driver WDDM 1.1 (else 1.0, and its compositor gives up)
        c->PresentationCaps.SupportKernelModeCommandBuffer = 1;
        c->PresentationCaps.AlignmentShift = 4; // the spec wants at least 2; pitches are 16-aligned
        // 2048 << 3: beyond the width told here GDI draws with the processor, and windows open already stay black where the screen grew
        c->PresentationCaps.MaxTextureWidthShift = c->PresentationCaps.MaxTextureHeightShift = 3;
#endif
        c->MaxQueuedFlipOnVSync = 1;
        c->FlipCaps.FlipOnVSyncMmIo = 1;
#ifdef SF_WIN7
        c->FlipCaps.FlipInterval = 1;
        c->FlipCaps.FlipImmediateMmIo = 1;
#endif
#ifndef SF_WIN7 // Windows 7 crashes (0x3B) with it
        c->SchedulingCaps.MultiEngineAware = 1;
#endif
#ifndef SF_WIN7
        c->SchedulingCaps.PreemptionAware = 1;
#endif
        c->GpuEngineTopology.NbAsymetricProcessingNodes = 1;
#ifndef SF_WIN7
        c->PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
        c->PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
        c->SupportNonVGA = TRUE;
        c->SupportPerEngineTDR = TRUE;
#endif
        return STATUS_SUCCESS;
    }
#ifdef SF_WIN7 // WDDM 1.1 asks with the first form of the question
    case DXGKQAITYPE_QUERYSEGMENT: {
        DXGK_QUERYSEGMENTOUT *o = a->pOutputData;
        DXGK_SEGMENTDESCRIPTOR *s = o->pSegmentDescriptor;
#else
    case DXGKQAITYPE_QUERYSEGMENT3: {
        DXGK_QUERYSEGMENTOUT3 *o = a->pOutputData;
        DXGK_SEGMENTDESCRIPTOR3 *s = o->pSegmentDescriptor;
#endif
        if (!s) {
            o->NbSegment = 3;
            return STATUS_SUCCESS;
        }
        RtlZeroMemory(s, 3 * sizeof *s);
        s[0].BaseAddress.QuadPart = SF_LOCAL_BASE;
#ifdef SF_WIN7 // Windows 7's compositor checks the graphics memory in 32 bits: 8 GiB reads as none
        s[0].Size = s[0].CommitLimit = 1u << 30;
#else
        s[0].Size = s[0].CommitLimit = (SIZE_T)SF_LOCAL_SIZE;
#endif
        s[1].Flags.Aperture = s[1].Flags.CpuVisible = s[1].Flags.CacheCoherent = 1;
        s[1].BaseAddress.QuadPart = SF_APERTURE_BASE;
        s[1].Size = s[1].CommitLimit = (SIZE_T)SF_APERTURE_SIZE;
        s[2].Flags.CpuVisible = 1;
        s[2].BaseAddress.QuadPart = SF_SCREEN_BASE;
        s[2].CpuTranslatedAddress.QuadPart = d->fbpa.QuadPart + SF_SCREEN_AT(d->fbsize);
        s[2].Size = s[2].CommitLimit = SF_SCREEN_SIZE(d->fbsize);
        o->PagingBufferSegmentId = 0;
        o->PagingBufferSize = 64 << 10;
        o->PagingBufferPrivateDataSize = 0;
        return STATUS_SUCCESS;
    }
    }
    say("sfkm: no answer about %d\n", a->Type);
    return STATUS_NOT_SUPPORTED;
}

/* ---- allocations ---- */
static ULONG dxgi(D3DDDIFORMAT f) {
    return f == D3DDDIFMT_A8R8G8B8 ? 87 : f == D3DDDIFMT_X8R8G8B8 ? 88 : f == D3DDDIFMT_A8B8G8R8 || f == D3DDDIFMT_X8B8G8R8 ? 28 : f == D3DDDIFMT_R5G6B5 ? 85 : f == D3DDDIFMT_A8 ? 65 : f == D3DDDIFMT_A2B10G10R10 ? 24 : 87;
}
static D3DDDIFORMAT d3d(ULONG f) {
    return f == 88 || f == 93 ? D3DDDIFMT_X8R8G8B8 : f == 28 || f == 29 || f == 27 ? D3DDDIFMT_A8B8G8R8 : f == 24 ? D3DDDIFMT_A2B10G10R10 : f == 10 ? D3DDDIFMT_A16B16G16R16F : f == 85 ? D3DDDIFMT_R5G6B5 : D3DDDIFMT_A8R8G8B8;
}
static NTSTATUS create_allocation(IN_CONST_HANDLE h, INOUT_PDXGKARG_CREATEALLOCATION a) {
    Dev *d = (Dev *)h;
    for (UINT i = 0; i < a->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *f = &a->pAllocationInfo[i];
        SfAlloc *s = f->pPrivateDriverData;
        if (f->PrivateDriverDataSize < sizeof *s || s->magic != SF_MAGIC || s->size > (SIZE_T)-1 - 4095)
            goto bad;
        KAlloc *k = ExAllocatePoolWithTag(NonPagedPoolNx, sizeof *k, 'lAfS');
        if (!k)
            goto bad;
        s->id = InterlockedIncrement(&d->ids);
        k->a = *s;
        f->hAllocation = k;
        f->Alignment = 4096;
        f->Size = (SIZE_T)((s->size + 4095) & ~4095ull);
        f->PitchAlignedSize = 0;
        f->HintedBank.Value = 0;
        f->PreferredSegment.Value = 0;
        f->EvictionSegmentSet = 0;
        f->MaximumRenamingListLength = 0;
        f->pAllocationUsageHint = 0;
        f->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
        f->Flags.Value = 0;
        if (s->kind == SFK_LINEAR) {
            f->Flags.CpuVisible = 1, f->Flags.Cached = 1;
            f->Flags.ExistingSysMem = (s->flags & SFA_READ) != 0; // the program's own memory: without this Windows takes other pages
            f->PreferredSegment.SegmentId0 = APERTURE;
            f->SupportedReadSegmentSet = f->SupportedWriteSegmentSet = 1 << (APERTURE - 1);
        } else if (s->flags & SFA_PRIMARY) {
            f->Flags.CpuVisible = 1;
            f->PreferredSegment.SegmentId0 = SCREEN;
            f->SupportedReadSegmentSet = f->SupportedWriteSegmentSet = 1 << (SCREEN - 1);
        } else {
            f->PreferredSegment.SegmentId0 = LOCAL;
            f->SupportedReadSegmentSet = f->SupportedWriteSegmentSet = 1 << (LOCAL - 1);
        }
        SfEntry e = {0};
        e.type = SFE_ALLOC, e.id = s->id, e.a = *s;
        push(d, &e);
        say("sfkm: allocation %d kind %d flags %x %dx%d format %d size %d\n", s->id, s->kind, s->flags, s->d.width, s->d.height, s->d.format, (ULONG)f->Size);
        continue;
    bad:
        while (i--) {
            SfEntry x = {0};
            KAlloc *y = a->pAllocationInfo[i].hAllocation;
            x.type = SFE_FREE, x.id = y->a.id;
            push(d, &x);
            ExFreePoolWithTag(y, 'lAfS');
        }
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}
static NTSTATUS destroy_allocation(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_DESTROYALLOCATION a) { TRACE("destroy_allocation");
    Dev *d = (Dev *)h;
    for (UINT i = 0; i < a->NumAllocations; i++) {
        KAlloc *k = a->pAllocationList[i];
        SfEntry e = {0};
        e.type = SFE_FREE, e.id = k->a.id;
        push(d, &e);
        ExFreePoolWithTag(k, 'lAfS');
    }
    return STATUS_SUCCESS;
}
static NTSTATUS describe_allocation(IN_CONST_HANDLE h, INOUT_PDXGKARG_DESCRIBEALLOCATION a) { TRACE("describe_allocation");
    Dev *d = (Dev *)h;
    KAlloc *k = a->hAllocation;
    a->Width = k->a.d.width, a->Height = k->a.d.height, a->Format = d3d(k->a.d.format);
    a->MultisampleMethod.NumSamples = a->MultisampleMethod.NumQualityLevels = 0;
#ifdef SF_WIN7 // exactly as the mode gives it (VSyncFreq), or Windows 7 does not flip to it
    a->RefreshRate.Numerator = d->hz * 1000, a->RefreshRate.Denominator = 1000;
#else
    a->RefreshRate.Numerator = d->hz, a->RefreshRate.Denominator = 1;
#endif
    a->PrivateDriverFormatAttribute = 0;
#ifndef SF_WIN7
    a->Flags.Value = 0;
    a->Rotation = D3DDDI_ROTATION_IDENTITY;
#endif
    return STATUS_SUCCESS;
}
static NTSTATUS standard_allocation(IN_CONST_HANDLE h, INOUT_PDXGKARG_GETSTANDARDALLOCATIONDRIVERDATA a) {
    SfAlloc s = {0}, *o = a->pAllocationPrivateDriverData;
    UINT w = 0, ht = 0, *pitch = 0;
    s.magic = SF_MAGIC, s.flags = SFA_STD, s.kind = SFK_LINEAR;
    s.d.format = 87;
    switch (a->StandardAllocationType) {
    case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE:
        w = a->pCreateSharedPrimarySurfaceData->Width, ht = a->pCreateSharedPrimarySurfaceData->Height;
        s.d.format = dxgi(a->pCreateSharedPrimarySurfaceData->Format);
        s.kind = SFK_TEXTURE, s.flags |= SFA_PRIMARY | SFA_SHARED;
        break;
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
        w = a->pCreateShadowSurfaceData->Width, ht = a->pCreateShadowSurfaceData->Height, pitch = &a->pCreateShadowSurfaceData->Pitch;
        s.d.format = dxgi(a->pCreateShadowSurfaceData->Format);
        break;
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
        w = a->pCreateStagingSurfaceData->Width, ht = a->pCreateStagingSurfaceData->Height, pitch = &a->pCreateStagingSurfaceData->Pitch;
        break;
#ifndef SF_VISTA // GDI draws with the processor there
    case D3DKMDT_STANDARDALLOCATION_GDISURFACE:
        w = a->pCreateGdiSurfaceData->Width, ht = a->pCreateGdiSurfaceData->Height, pitch = &a->pCreateGdiSurfaceData->Pitch;
        s.d.format = dxgi(a->pCreateGdiSurfaceData->Format);
        s.flags |= SFA_SHARED;
        if (a->pCreateGdiSurfaceData->Type == D3DKMDT_GDISURFACE_TEXTURE || a->pCreateGdiSurfaceData->Type == D3DKMDT_GDISURFACE_STAGING)
            s.kind = SFK_TEXTURE;
        break;
#endif
    default: return STATUS_NOT_SUPPORTED;
    }
    s.d.dim = 3, s.d.width = w, s.d.height = ht, s.d.depth = s.d.mips = s.d.array = s.d.samples = 1, s.d.bind = 0x28;
    unsigned b, sl, p;
    sf_bytes(s.d.format, &b);
    sf_layout(&s.d, 0, &p, &sl);
    s.pitch = p, s.size = sl;
    if (s.kind == SFK_LINEAR)
        s.flags |= SFA_CPU;
    if (o) {
        if (a->AllocationPrivateDriverDataSize < sizeof s)
            return STATUS_BUFFER_TOO_SMALL;
        *o = s;
        if (pitch)
            *pitch = p;
#ifndef SF_VISTA
        say("sfkm: standard %d (%d) %dx%d kind %d format %d pitch %d\n", a->StandardAllocationType, a->StandardAllocationType == D3DKMDT_STANDARDALLOCATION_GDISURFACE ? a->pCreateGdiSurfaceData->Type : 0, w, ht, s.kind, s.d.format, p);
#endif
    }
    a->AllocationPrivateDriverDataSize = sizeof s, a->ResourcePrivateDriverDataSize = 0;
    return STATUS_SUCCESS;
}
static NTSTATUS open_allocation(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_OPENALLOCATION a) { TRACE("open_allocation");
    KDevice *k = (KDevice *)h;
    for (UINT i = 0; i < a->NumAllocations; i++) {
        DXGKARGCB_GETHANDLEDATA q = {0};
        q.hObject = a->pOpenAllocation[i].hAllocation;
        q.Type = DXGK_HANDLE_ALLOCATION;
        KAlloc *x = k->d->dx.DxgkCbGetHandleData(&q);
        if (!x)
            return STATUS_INVALID_HANDLE;
        a->pOpenAllocation[i].hDeviceSpecificAllocation = x; // the allocation outlives every opening of it
    }
    return STATUS_SUCCESS;
}
static NTSTATUS close_allocation(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_CLOSEALLOCATION a) { TRACE("close_allocation"); return STATUS_SUCCESS; }

/* ---- devices and contexts ---- */
static NTSTATUS create_device(IN_CONST_HANDLE h, INOUT_PDXGKARG_CREATEDEVICE a) { TRACE("create_device");
    KDevice *k = ExAllocatePoolWithTag(NonPagedPoolNx, sizeof *k, 'vDfS');
    if (!k)
        return STATUS_NO_MEMORY;
    k->rt = a->hDevice, k->d = (Dev *)h;
#ifdef SF_WIN7 // its own number: the Mac keeps each one's object ids apart by it
    k->num = InterlockedIncrement(&k->d->ids);
#endif
    a->hDevice = k;
#ifdef SF_WIN7 // Windows 7 passes where the sizes of the device's buffers go (pInfo), not flags
    if (a->pInfo) {
        RtlZeroMemory(a->pInfo, sizeof *a->pInfo);
        a->pInfo->DmaBufferSize = DMA;
        a->pInfo->AllocationListSize = a->pInfo->PatchLocationListSize = REFS;
    }
#endif
    return STATUS_SUCCESS;
}
static NTSTATUS destroy_device(IN_CONST_HANDLE h) { TRACE("destroy_device");
#ifdef SF_WIN7 // the Mac forgets this device's objects
    SfEntry end = {0};
    end.type = SFE_CONTEXT_END, end.context = ((KDevice *)h)->num;
    push(((KDevice *)h)->d, &end);
#endif
    ExFreePoolWithTag((void *)h, 'vDfS');
    return STATUS_SUCCESS;
}
static NTSTATUS create_context(IN_CONST_HANDLE h, INOUT_PDXGKARG_CREATECONTEXT a) { TRACE("create_context");
    KDevice *v = (KDevice *)h;
    KContext *k = ExAllocatePoolWithTag(NonPagedPoolNx, sizeof *k, 'xCfS');
    if (!k)
        return STATUS_NO_MEMORY;
    k->d = v->d, k->num = InterlockedIncrement(&v->d->ids);
    a->hContext = k;
    RtlZeroMemory(&a->ContextInfo, sizeof a->ContextInfo);
    a->ContextInfo.DmaBufferSize = DMA;
    a->ContextInfo.AllocationListSize = a->ContextInfo.PatchLocationListSize = REFS;
    say("sfkm: context %d flags %x\n", k->num, a->Flags.Value);
    return STATUS_SUCCESS;
}
static NTSTATUS destroy_context(IN_CONST_HANDLE h) { TRACE("destroy_context");
    KContext *k = (KContext *)h;
    SfEntry e = {0};
    e.type = SFE_CONTEXT_END, e.context = k->num;
    push(k->d, &e);
    ExFreePoolWithTag(k, 'xCfS');
    return STATUS_SUCCESS;
}

/* ---- buffers of commands ---- */
static sf32 *head(void *at, ULONG context, ULONG refs, ULONG words) { // and returns where the commands go
    SfHead *h = at;
    h->magic = SF_MAGIC, h->context = context, h->refs = refs, h->bytes = sizeof *h + refs * sizeof(SfRef) + words * 4;
    return (sf32 *)((SfRef *)(h + 1) + refs);
}
static void refer(void *at, ULONG i, const DXGK_ALLOCATIONLIST *l, ULONG index, D3DDDI_PATCHLOCATIONLIST *p) {
    SfRef *r = (SfRef *)((SfHead *)at + 1) + i;
    KAlloc *k = l->hDeviceSpecificAllocation;
    r->id = k ? k->a.id : 0, r->write = l->WriteOperation, r->address = l->PhysicalAddress.QuadPart;
    RtlZeroMemory(p, sizeof *p);
    p->AllocationIndex = index, p->SlotId = i;
    p->PatchOffset = (ULONG)((UCHAR *)&r->address - (UCHAR *)at);
}
#if defined SF_WIN7 && !defined SF_VISTA
/* Windows 7's GDI acceleration (DxgkDdiRenderKm). Without it Windows 7 calls the driver WDDM 1.0, and its compositor
   refuses to run. GDI packs small bitmaps into blocks of their own inside one surface: such a source comes with a pitch
   (SrcPitch) unlike the surface's, and ClearType's coverage likewise with AlphaSurfPitch and offsets. */
static int rop_bitblt(UINT rop, UINT rop3) { // DXGK_GDIROP_BITBLT as a GDI rop3; -1: not a known one
    static const UCHAR t[] = {0xcc, 0x66, 0x88, 0xee};
    return rop == DXGK_GDIROP_ROP3 ? (int)(rop3 & 0xff) : rop >= 1 && rop <= 4 ? t[rop - 1] : -1;
}
static int rop_fill(UINT rop, UINT rop3) { // DXGK_GDIROP_COLORFILL
    static const UCHAR t[] = {0xf0, 0x5a, 0xa5, 0x55, 0xa0, 0xfa};
    return rop == DXGK_GDIROPCF_ROP3 ? (int)(rop3 & 0xff) : rop >= 1 && rop <= 6 ? t[rop - 1] : -1;
}
#if defined SAY
static volatile LONG ops_seen[8][256];
#endif
enum { GDI_RECTS = 1024, GDI_AT = 20 }; // subrects in one command; MultipassOffset: byte offset of the GDI command | chunk of its subrects << GDI_AT
// GDI's drawing (Windows 7's cdd). Plain copies and fills use SFC_BLT and SFC_FILL; everything else SFC_GDI (sfgpu.h).
static NTSTATUS render_km(IN_CONST_HANDLE h, INOUT_PDXGKARG_RENDER a) { TRACE("render_km");
    KContext *k = (KContext *)h;
    UINT at = a->MultipassOffset & ((1u << GDI_AT) - 1), chunk = a->MultipassOffset >> GDI_AT;
    if (a->CommandLength >= 1u << GDI_AT || at > a->CommandLength)
        return STATUS_INVALID_PARAMETER;
    const UCHAR *c = (const UCHAR *)a->pCommand + at, *e = (const UCHAR *)a->pCommand + a->CommandLength;
    UCHAR *base = a->pDmaBuffer, *dma = base, *end = dma + a->DmaSize;
    D3DDDI_PATCHLOCATIONLIST *patch = a->pPatchLocationListOut, *pend = patch + a->PatchLocationListOutSize;
    const ULONG head_size = (ULONG)FIELD_OFFSET(DXGK_RENDERKM_COMMAND, Command);
    while ((SIZE_T)(e - c) >= head_size) {
        const DXGK_RENDERKM_COMMAND *r = (const DXGK_RENDERKM_COMMAND *)c;
        if (r->CommandSize < head_size || r->CommandSize > (SIZE_T)(e - c))
            return STATUS_INVALID_PARAMETER;
        // what to send: op SFC_BLT, SFC_FILL or SFC_GDI; allocations (~0u: none); the rest of SFC_GDI's words
        ULONG op = 0, idx[3] = {~0u, ~0u, ~0u}, n = 0, mode = 0, color = 0, param = 0, need = 0, sp = 0;
        int rop = 0xcc;
        const RECT *sub = 0, *sr = 0, *dr = 0;
        RECT none = {0}, ct = {0};
        switch (r->OpCode) {
        case DXGK_GDIOP_BITBLT: {
            const DXGK_GDIARG_BITBLT *x = &r->Command.BitBlt;
            need = sizeof *x;
            if (r->CommandSize < head_size + need) return STATUS_INVALID_PARAMETER;
            idx[0] = x->SrcAllocationIndex, idx[1] = x->DstAllocationIndex, n = x->NumSubRects, sub = x->pSubRects, sr = &x->SrcRect, dr = &x->DstRect, sp = x->SrcPitch;
            rop = rop_bitblt(x->Rop, x->Rop3), op = rop == 0xcc ? SFC_BLT : SFC_GDI;
            break;
        }
        case DXGK_GDIOP_COLORFILL: {
            const DXGK_GDIARG_COLORFILL *x = &r->Command.ColorFill;
            need = sizeof *x;
            if (r->CommandSize < head_size + need) return STATUS_INVALID_PARAMETER;
            idx[1] = x->DstAllocationIndex, n = x->NumSubRects, sub = x->pSubRects, dr = &x->DstRect, color = x->Color;
            rop = rop_fill(x->Rop, x->Rop3), op = rop == 0xf0 ? SFC_FILL : SFC_GDI;
            break;
        }
        case DXGK_GDIOP_ALPHABLEND: {
            const DXGK_GDIARG_ALPHABLEND *x = &r->Command.AlphaBlend;
            need = sizeof *x;
            if (r->CommandSize < head_size + need) return STATUS_INVALID_PARAMETER;
            idx[0] = x->SrcAllocationIndex, idx[1] = x->DstAllocationIndex, n = x->NumSubRects, sub = x->pSubRects, sr = &x->SrcRect, dr = &x->DstRect, sp = x->SrcPitch;
            op = SFC_GDI, mode = 1, param = x->SourceConstantAlpha | (x->SourceHasAlpha ? 0x100 : 0) | 0x10000; // filtered when stretched
            break;
        }
        case DXGK_GDIOP_STRETCHBLT: {
            const DXGK_GDIARG_STRETCHBLT *x = &r->Command.StretchBlt;
            need = sizeof *x;
            if (r->CommandSize < head_size + need) return STATUS_INVALID_PARAMETER;
            idx[0] = x->SrcAllocationIndex, idx[1] = x->DstAllocationIndex, n = x->NumSubRects, sub = x->pSubRects, sr = &x->SrcRect, dr = &x->DstRect, sp = x->SrcPitch;
            op = SFC_GDI, param = (x->Mode == 4 ? 0x10000 : 0) | (x->MirrorX ? 0x20000 : 0) | (x->MirrorY ? 0x40000 : 0); // HALFTONE: filtered
            break;
        }
        case DXGK_GDIOP_TRANSPARENTBLT: {
            const DXGK_GDIARG_TRANSPARENTBLT *x = &r->Command.TransparentBlt;
            need = sizeof *x;
            if (r->CommandSize < head_size + need) return STATUS_INVALID_PARAMETER;
            idx[0] = x->SrcAllocationIndex, idx[1] = x->DstAllocationIndex, n = x->NumSubRects, sub = x->pSubRects, sr = &x->SrcRect, dr = &x->DstRect, sp = x->SrcPitch;
            op = SFC_GDI, mode = 2, color = x->Color, param = x->Flags.HonorAlpha;
            break;
        }
        case DXGK_GDIOP_CLEARTYPEBLEND: {
            const DXGK_GDIARG_CLEARTYPEBLEND *x = &r->Command.ClearTypeBlend;
            need = sizeof *x;
            if (r->CommandSize < head_size + need) return STATUS_INVALID_PARAMETER;
            idx[1] = x->DstAllocationIndex, idx[2] = x->AlphaSurfAllocationIndex, n = x->NumSubRects, sub = x->pSubRects, dr = &x->DstRect;
            op = SFC_GDI, mode = 3, color = x->Color2, param = x->Gamma;
            ct.left = x->DstToAlphaOffsetX, ct.top = x->DstToAlphaOffsetY, ct.right = x->AlphaSurfPitch, sr = &ct; // the coverage is a block of its own in the alpha surface's memory
            break;
        }
        case DXGK_GDIOP_ESCAPE: // nothing to do
            break;
        default:
            return STATUS_INVALID_PARAMETER;
        }
        if (rop < 0)
            return STATUS_INVALID_PARAMETER;
#if defined SAY
        if (r->OpCode < 8 && InterlockedIncrement(&ops_seen[r->OpCode][rop & 0xff]) == 1)
            say("sfkm: gdi op %d rop3 %x\n", r->OpCode, rop);
#endif
        if (op) {
            for (int i = 0; i < 3; i++)
                if (idx[i] != ~0u && idx[i] >= a->AllocationListSize)
                    return STATUS_INVALID_PARAMETER;
            if (op != SFC_FILL && idx[0] != ~0u && r->OpCode != DXGK_GDIOP_CLEARTYPEBLEND) { // a source in a block of its own: its pitch (GDI packs small bitmaps into one surface)
                KAlloc *q = a->pAllocationList[idx[0]].hDeviceSpecificAllocation;
                if (q && sp && sp != q->a.pitch)
                    op = SFC_GDI;
                else
                    sp = 0;
            } else
                sp = 0;
            ULONG refs = 0, slot[3] = {~0u, ~0u, ~0u};
            for (int i = 0; i < 3; i++)
                if (idx[i] != ~0u)
                    slot[i] = refs++;
            ULONG words = op == SFC_BLT ? 13 : op == SFC_FILL ? 4 : 18, fixed = sizeof(SfHead) + refs * sizeof(SfRef) + words * 4;
            if (!sr)
                sr = &none;
            if (!n)
                n = 1, sub = dr; // no subrects: the destination rect
            if (n > ((1u << (32 - GDI_AT)) - 1) * GDI_RECTS)
                return STATUS_INVALID_PARAMETER; // more chunks than MultipassOffset can count
            for (; chunk * GDI_RECTS < n; chunk++) { // the subrects in chunks
                ULONG from = chunk * GDI_RECTS, m = min(n - from, (ULONG)GDI_RECTS);
                if ((ULONG)(end - dma) < fixed + m * 16 || (ULONG)(pend - patch) < refs) {
                    if (fixed + m * 16 > DMA || refs > REFS)
                        return STATUS_INVALID_PARAMETER; // could never fit
                    a->MultipassOffset = (UINT)(c - (const UCHAR *)a->pCommand) | chunk << GDI_AT;
                    a->pDmaBuffer = dma, a->pPatchLocationListOut = patch;
                    return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
                }
                sf32 *o = head(dma, k->num, refs, words + m * 4);
                for (int i = 0; i < 3; i++)
                    if (slot[i] != ~0u) {
                        refer(dma, slot[i], &a->pAllocationList[idx[i]], idx[i], &patch[slot[i]]);
                        patch[slot[i]].PatchOffset += (ULONG)(dma - base); // Patch counts from the start of the buffer
                    }
                if (op == SFC_BLT) {
                    o[0] = SF_OP(SFC_BLT, words + m * 4), o[1] = slot[0], o[2] = slot[1];
                    RtlCopyMemory(o + 3, sr, 16), RtlCopyMemory(o + 7, dr, 16);
                    o[11] = 0, o[12] = m;
                } else if (op == SFC_FILL) {
                    o[0] = SF_OP(SFC_FILL, words + m * 4), o[1] = slot[1], o[2] = color, o[3] = m;
                } else {
                    o[0] = SF_OP(SFC_GDI, words + m * 4), o[1] = slot[0], o[2] = slot[1], o[3] = slot[2], o[4] = mode, o[5] = (sf32)rop, o[6] = color, o[7] = param;
                    RtlCopyMemory(o + 8, sr, 16), RtlCopyMemory(o + 12, dr, 16);
                    o[16] = sp, o[17] = m;
                }
                __try {
                    RtlCopyMemory(o + words, sub + from, m * 16);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    return STATUS_INVALID_PARAMETER;
                }
                dma = (UCHAR *)(o + words + m * 4), patch += refs;
            }
        }
        chunk = 0;
        c += r->CommandSize;
    }
    a->pDmaBuffer = dma, a->pPatchLocationListOut = patch, a->MultipassOffset = 0;
    return STATUS_SUCCESS;
}
#endif
static NTSTATUS render(IN_CONST_HANDLE h, INOUT_PDXGKARG_RENDER a) { TRACE("render");
    KContext *k = (KContext *)h;
    ULONG n = a->AllocationListSize, bytes = sizeof(SfHead) + n * sizeof(SfRef) + a->CommandLength;
    if (a->CommandLength & 3)
        return STATUS_INVALID_PARAMETER;
    if (bytes > a->DmaSize || n > a->PatchLocationListOutSize)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    sf32 *c = head(a->pDmaBuffer, k->num, n, a->CommandLength / 4);
    for (ULONG i = 0; i < n; i++)
        refer(a->pDmaBuffer, i, &a->pAllocationList[i], i, &a->pPatchLocationListOut[i]);
    __try {
        copy(c, a->pCommand, a->CommandLength);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_PARAMETER;
    }
    a->pDmaBuffer = (UCHAR *)a->pDmaBuffer + bytes;
    a->pPatchLocationListOut += n;
    return STATUS_SUCCESS;
}
static NTSTATUS present(IN_CONST_HANDLE h, INOUT_PDXGKARG_PRESENT a) { TRACE("present");
    KContext *k = (KContext *)h;
    const DXGK_ALLOCATIONLIST *s = &a->pAllocationList[DXGK_PRESENT_SOURCE_INDEX], *t = &a->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX];
    if (!a->Flags.Blt && !a->Flags.ColorFill) { // a flip: SetVidPnSourceAddress does it
        if (!a->pDmaBuffer)
            return STATUS_SUCCESS;
        head(a->pDmaBuffer, k->num, 0, 0);
        a->pDmaBuffer = (UCHAR *)a->pDmaBuffer + sizeof(SfHead);
        return STATUS_SUCCESS;
    }
    ULONG blt = a->Flags.Blt, refs = blt ? 2 : 1, fixed = sizeof(SfHead) + refs * sizeof(SfRef) + 64;
    ULONG from = a->MultipassOffset, n = a->SubRectCnt - from;
    if (a->DmaSize < fixed + 16 || a->PatchLocationListOutSize < refs)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    if (n > (a->DmaSize - fixed) / 16)
        n = (a->DmaSize - fixed) / 16;
    ULONG words = (blt ? 13 : 4) + n * 4;
    sf32 *c = head(a->pDmaBuffer, k->num, refs, words);
    if (blt) {
        refer(a->pDmaBuffer, 0, s, DXGK_PRESENT_SOURCE_INDEX, &a->pPatchLocationListOut[0]);
        refer(a->pDmaBuffer, 1, t, DXGK_PRESENT_DESTINATION_INDEX, &a->pPatchLocationListOut[1]);
        c[0] = SF_OP(SFC_BLT, words), c[1] = 0, c[2] = 1;
        RtlCopyMemory(c + 3, &a->SrcRect, 16), RtlCopyMemory(c + 7, &a->DstRect, 16);
        c[11] = 0, c[12] = n;
        c += 13;
    } else {
        refer(a->pDmaBuffer, 0, t, DXGK_PRESENT_DESTINATION_INDEX, &a->pPatchLocationListOut[0]);
        c[0] = SF_OP(SFC_FILL, words), c[1] = 0, c[2] = a->Color, c[3] = n;
        c += 4;
    }
    __try {
        RtlCopyMemory(c, a->pDstSubRects + from, n * 16);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_PARAMETER;
    }
    a->pDmaBuffer = (UCHAR *)(c + n * 4);
    a->pPatchLocationListOut += refs;
    if (from + n < a->SubRectCnt) {
        a->MultipassOffset = from + n;
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    return STATUS_SUCCESS;
}
static NTSTATUS patch(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_PATCH a) {
    for (UINT i = a->PatchLocationListSubmissionStart; i < a->PatchLocationListSubmissionStart + a->PatchLocationListSubmissionLength; i++) {
        const D3DDDI_PATCHLOCATIONLIST *p = &a->pPatchLocationList[i];
        if (p->AllocationIndex < a->AllocationListSize && p->PatchOffset + 8 <= a->DmaBufferSize)
            *(UNALIGNED ULONGLONG *)((UCHAR *)a->pDmaBuffer + p->PatchOffset) = a->pAllocationList[p->AllocationIndex].PhysicalAddress.QuadPart + p->AllocationOffset;
    }
    return STATUS_SUCCESS;
}
static NTSTATUS submit(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_SUBMITCOMMAND a) { TRACE("submit");
    SfEntry e = {0};
    e.type = SFE_SUBMIT, e.fence = a->SubmissionFenceId;
    e.size = a->DmaBufferSubmissionEndOffset - a->DmaBufferSubmissionStartOffset;
    e.address = a->DmaBufferPhysicalAddress.QuadPart + a->DmaBufferSubmissionStartOffset;
    push((Dev *)h, &e);
    return STATUS_SUCCESS;
}
static NTSTATUS preempt(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_PREEMPTCOMMAND a) { TRACE("preempt");
    SfEntry e = {0};
    e.type = SFE_PREEMPT, e.fence = a->PreemptionFenceId;
    push((Dev *)h, &e);
    return STATUS_SUCCESS;
}
static NTSTATUS paging(IN_CONST_HANDLE h, IN_PDXGKARG_BUILDPAGINGBUFFER a) { TRACE("paging");
    sf32 *c;
    if (a->DmaSize < 64)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    switch (a->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT: { // the Mac learns which pages are behind it
        SIZE_T from = a->MultipassOffset, n = a->MapApertureSegment.NumberOfPages - from, most = (a->DmaSize - 32) / 8;
        PFN_NUMBER *p = MmGetMdlPfnArray(a->MapApertureSegment.pMdl) + a->MapApertureSegment.MdlOffset + from;
        if (n > most)
            n = most;
        c = head(a->pDmaBuffer, 0, 0, (ULONG)(3 + n * 2));
        c[0] = SF_OP(SFC_MAP, 3 + n * 2), c[1] = (ULONG)(a->MapApertureSegment.OffsetInPages + from), c[2] = (ULONG)n;
        for (SIZE_T i = 0; i < n; i++)
            c[3 + i * 2] = (ULONG)p[i], c[4 + i * 2] = (ULONG)(p[i] >> 32);
        a->pDmaBuffer = c + 3 + n * 2;
        if (from + n < a->MapApertureSegment.NumberOfPages) {
            a->MultipassOffset = (UINT)(from + n);
            return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        }
        return STATUS_SUCCESS;
    }
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        c = head(a->pDmaBuffer, 0, 0, 3);
        c[0] = SF_OP(SFC_MAP, 3), c[1] = (ULONG)a->UnmapApertureSegment.OffsetInPages, c[2] = (ULONG)a->UnmapApertureSegment.NumberOfPages;
        a->pDmaBuffer = c + 3;
        return STATUS_SUCCESS;
    case DXGK_OPERATION_FILL:
        if (a->Fill.Destination.SegmentId == APERTURE)
            say("sfkm: a fill of the aperture\n");
        break;
    }
    head(a->pDmaBuffer, 0, 0, 0); // contents that only the Mac has stay there
    a->pDmaBuffer = (UCHAR *)a->pDmaBuffer + sizeof(SfHead);
    return STATUS_SUCCESS;
}
static NTSTATUS current_fence(IN_CONST_HANDLE h, INOUT_PDXGKARG_QUERYCURRENTFENCE a) {
    Dev *d = (Dev *)h;
    a->CurrentFence = d->sh ? d->sh->fence : 0;
    return STATUS_SUCCESS;
}

/* ---- when Windows has waited too long ---- */
#ifndef SF_WIN7
static NTSTATUS engine_group(IN_CONST_HANDLE h, INOUT_DXGKARG_QUERYDEPENDENTENGINEGROUP a) { TRACE("engine_group");
    a->DependentNodeOrdinalMask = 1;
    return STATUS_SUCCESS;
}
static NTSTATUS engine_status(IN_CONST_HANDLE h, INOUT_PDXGKARG_QUERYENGINESTATUS a) { TRACE("engine_status");
    a->EngineStatus.Responsive = 1;
    return STATUS_SUCCESS;
}
static NTSTATUS reset_engine(IN_CONST_HANDLE h, INOUT_PDXGKARG_RESETENGINE a) { TRACE("reset_engine");
    Dev *d = (Dev *)h;
    say("sfkm: reset of the engine, fence %x\n", d->sh->fence);
    a->LastAbortedFenceId = d->sh->fence;
    return STATUS_UNSUCCESSFUL;
}
#endif
static NTSTATUS reset_timeout(IN_CONST_HANDLE h) {
    Dev *d = (Dev *)h;
    LARGE_INTEGER ms = {.QuadPart = -10000};
    say("sfkm: timeout, head %d tail %d fence %x\n", d->sh->head, d->sh->tail, d->sh->fence);
    for (int i = 0; i < 1000 && d->sh->head != d->sh->tail; i++)
        KeDelayExecutionThread(KernelMode, FALSE, &ms);
    return STATUS_SUCCESS;
}
static NTSTATUS restart_timeout(IN_CONST_HANDLE h) { return STATUS_SUCCESS; }
static NTSTATUS debug_info(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_COLLECTDBGINFO a) { return STATUS_SUCCESS; }
static NTSTATUS escape(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_ESCAPE a) {
#ifdef SAY // what the user's half has to say
    char b[140];
    ULONG n = min(a->PrivateDriverDataSize, 138);
    RtlCopyMemory(b, a->pPrivateDriverData, n);
    b[n] = 0;
    say("%s", b);
    return STATUS_SUCCESS;
#else
    return STATUS_NOT_SUPPORTED;
#endif
}

/* ---- the screen ---- */
static NTSTATUS source_address(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_SETVIDPNSOURCEADDRESS a) { TRACE("source_address");
    Dev *d = (Dev *)h;
    KAlloc *k = a->hAllocation;
    d->address = a->PrimaryAddress;
    if (k) {
        d->shown = k->a.id;
        if (d->visible)
            wr(d, SFR_FLIP, k->a.id);
    }
    return STATUS_SUCCESS;
}
static NTSTATUS visibility(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_SETVIDPNSOURCEVISIBILITY a) { TRACE("visibility");
    Dev *d = (Dev *)h;
    d->visible = a->Visible;
    if (a->Visible)
        wr(d, SFR_FLIP, d->shown);
    else {
        wr(d, SFR_FLIP, 0);
        RtlZeroMemory((void *)d->fb, (SIZE_T)d->pitch * d->h);
    }
    return STATUS_SUCCESS;
}

#ifdef SAY // what a crash was about
NTSYSAPI USHORT NTAPI RtlCaptureStackBackTrace(ULONG, ULONG, PVOID *, PULONG);
typedef struct { LIST_ENTRY l; PVOID x[4]; PVOID base; PVOID entry; ULONG size; UNICODE_STRING full, name; } Module;
extern __declspec(dllimport) ULONG_PTR KiBugCheckData[5];
static LIST_ENTRY *modules;
static KBUGCHECK_CALLBACK_RECORD record;
static void crashed(PVOID b, ULONG n) {
    void *f[40];
    ULONG_PTR *k = KiBugCheckData;
    say("crash %x: %x%08x %x%08x %x%08x %x%08x\n", (ULONG)k[0], (ULONG)(k[1] >> 32), (ULONG)k[1], (ULONG)(k[2] >> 32), (ULONG)k[2], (ULONG)(k[3] >> 32), (ULONG)k[3], (ULONG)(k[4] >> 32), (ULONG)k[4]);
    n = RtlCaptureStackBackTrace(0, 40, f, 0);
    for (ULONG i = 0; i < n + 4; i++) {
        UCHAR *a = i < n ? f[i] : (UCHAR *)k[1 + i - n];
        for (LIST_ENTRY *e = modules->Flink; e != modules; e = e->Flink) {
            Module *m = (Module *)e;
            if (a >= (UCHAR *)m->base && a < (UCHAR *)m->base + m->size) {
                char c[40];
                ULONG j = 0;
                for (; j < 39 && j < m->name.Length / 2u; j++)
                    c[j] = (char)m->name.Buffer[j];
                c[j] = 0;
                say("  %s+%x\n", c, (ULONG)(a - (UCHAR *)m->base));
            }
        }
    }
}
#endif
#ifdef SF_WIN7 // Windows 7's kernel turns the adapter down unless these are there too; none of them has anything to do here
static NTSTATUS acpi_event(IN_CONST_PVOID ctx, IN_DXGK_EVENT_TYPE t, IN_ULONG e, IN_PVOID a, OUT_PULONG f) { TRACE("acpi_event"); *f = 0; return STATUS_SUCCESS; }
static void etw(IN_BOOLEAN on, IN_ULONG f, IN_UCHAR l) {}
static NTSTATUS swizzle(IN_CONST_HANDLE h, INOUT_PDXGKARG_ACQUIRESWIZZLINGRANGE a) { TRACE("swizzle"); return STATUS_NOT_SUPPORTED; }
static NTSTATUS unswizzle(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_RELEASESWIZZLINGRANGE a) { TRACE("unswizzle"); return STATUS_NOT_SUPPORTED; }
static NTSTATUS palette(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_SETPALETTE a) { TRACE("palette"); return STATUS_SUCCESS; }
static NTSTATUS stop_capture(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_STOPCAPTURE a) { TRACE("stop_capture"); return STATUS_SUCCESS; }
static NTSTATUS overlay_create(IN_CONST_HANDLE h, INOUT_PDXGKARG_CREATEOVERLAY a) { TRACE("overlay"); return STATUS_NOT_SUPPORTED; }
static NTSTATUS overlay_update(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_UPDATEOVERLAY a) { return STATUS_NOT_SUPPORTED; }
static NTSTATUS overlay_flip(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_FLIPOVERLAY a) { return STATUS_NOT_SUPPORTED; }
static NTSTATUS overlay_destroy(IN_CONST_HANDLE h) { return STATUS_SUCCESS; }
static NTSTATUS topology(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_RECOMMENDVIDPNTOPOLOGY_CONST a) { TRACE("topology"); return STATUS_GRAPHICS_NO_RECOMMENDED_VIDPN_TOPOLOGY; }
static NTSTATUS private_format(IN_CONST_HANDLE h, IN_CONST_PDXGKARG_SETDISPLAYPRIVATEDRIVERFORMAT a) { TRACE("private_format"); return STATUS_NOT_SUPPORTED; }
#endif
NTSTATUS DriverEntry(DRIVER_OBJECT *o, UNICODE_STRING *path) {
    DRIVER_INITIALIZATION_DATA k = {0};
    k.Version = DXGKDDI_INTERFACE_VERSION;
    k.DxgkDdiAddDevice = add;
    k.DxgkDdiStartDevice = start;
    k.DxgkDdiStopDevice = stop;
    k.DxgkDdiRemoveDevice = remove_;
    k.DxgkDdiDispatchIoRequest = ioctl_;
    k.DxgkDdiInterruptRoutine = isr;
    k.DxgkDdiDpcRoutine = dpc;
    k.DxgkDdiQueryChildRelations = relations;
    k.DxgkDdiQueryChildStatus = child_status;
    k.DxgkDdiQueryDeviceDescriptor = descriptor;
    k.DxgkDdiSetPowerState = power;
    k.DxgkDdiResetDevice = reset;
    k.DxgkDdiUnload = unload;
    k.DxgkDdiQueryInterface = interface_;
    k.DxgkDdiQueryAdapterInfo = caps;
    k.DxgkDdiCreateDevice = create_device;
    k.DxgkDdiDestroyDevice = destroy_device;
    k.DxgkDdiCreateContext = create_context;
    k.DxgkDdiDestroyContext = destroy_context;
    k.DxgkDdiCreateAllocation = create_allocation;
    k.DxgkDdiDestroyAllocation = destroy_allocation;
    k.DxgkDdiDescribeAllocation = describe_allocation;
    k.DxgkDdiGetStandardAllocationDriverData = standard_allocation;
    k.DxgkDdiOpenAllocation = open_allocation;
    k.DxgkDdiCloseAllocation = close_allocation;
    k.DxgkDdiRender = render;
#if defined SF_WIN7 && !defined SF_VISTA // Vista (WDDM 1.0) draws GDI itself
    k.DxgkDdiRenderKm = render_km;
#endif
    k.DxgkDdiPresent = present;
    k.DxgkDdiPatch = patch;
    k.DxgkDdiSubmitCommand = submit;
    k.DxgkDdiPreemptCommand = preempt;
    k.DxgkDdiBuildPagingBuffer = paging;
    k.DxgkDdiQueryCurrentFence = current_fence;
#ifndef SF_WIN7
    k.DxgkDdiQueryDependentEngineGroup = engine_group;
    k.DxgkDdiQueryEngineStatus = engine_status;
    k.DxgkDdiResetEngine = reset_engine;
#endif
    k.DxgkDdiResetFromTimeout = reset_timeout;
    k.DxgkDdiRestartFromTimeout = restart_timeout;
    k.DxgkDdiCollectDbgInfo = debug_info;
    k.DxgkDdiEscape = escape;
    k.DxgkDdiSetPointerPosition = pointer_position;
    k.DxgkDdiSetPointerShape = pointer_shape;
    k.DxgkDdiIsSupportedVidPn = supported;
    k.DxgkDdiRecommendFunctionalVidPn = recommend_vidpn;
    k.DxgkDdiEnumVidPnCofuncModality = cofunc;
    k.DxgkDdiSetVidPnSourceAddress = source_address;
    k.DxgkDdiSetVidPnSourceVisibility = visibility;
    k.DxgkDdiCommitVidPn = commit;
    k.DxgkDdiUpdateActiveVidPnPresentPath = path_update;
    k.DxgkDdiRecommendMonitorModes = monitor_modes;
    k.DxgkDdiGetScanLine = scanline;
    k.DxgkDdiControlInterrupt = control_interrupt;
#ifndef SF_VISTA
    k.DxgkDdiQueryVidPnHWCapability = hw_caps;
#endif
#ifdef SF_WIN7
    k.DxgkDdiNotifyAcpiEvent = acpi_event;
    k.DxgkDdiControlEtwLogging = etw;
    k.DxgkDdiAcquireSwizzlingRange = swizzle;
    k.DxgkDdiReleaseSwizzlingRange = unswizzle;
    k.DxgkDdiSetPalette = palette;
    k.DxgkDdiStopCapture = stop_capture;
    k.DxgkDdiCreateOverlay = overlay_create;
    k.DxgkDdiUpdateOverlay = overlay_update;
    k.DxgkDdiFlipOverlay = overlay_flip;
    k.DxgkDdiDestroyOverlay = overlay_destroy;
    k.DxgkDdiSetDisplayPrivateDriverFormat = private_format;
    k.DxgkDdiRecommendVidPnTopology = topology;
#else
    k.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = stop_release;
    k.DxgkDdiSystemDisplayEnable = crash_on;
    k.DxgkDdiSystemDisplayWrite = crash_write;
#endif
    say("sfkm: entry\n");
#ifdef SAY
    UNICODE_STRING u;
    RtlInitUnicodeString(&u, L"PsLoadedModuleList");
    modules = MmGetSystemRoutineAddress(&u);
    KeInitializeCallbackRecord(&record);
    KeRegisterBugCheckCallback(&record, crashed, 0, 0, (PUCHAR)"sfkm");
#endif
    NTSTATUS s = DxgkInitialize(o, path, &k);
    say("sfkm: init %x\n", s);
    return s;
}
