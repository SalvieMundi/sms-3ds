#include <stdio.h>
#include <stdlib.h>
static void trap(const char* n) { fprintf(stderr, "j3d stub reached: %s\n", n); abort(); }
void GXCallDisplayList(void) { trap("GXCallDisplayList"); }
void GXInitTexCacheRegion(void) { trap("GXInitTexCacheRegion"); }
void GXInitTexObj(void) { trap("GXInitTexObj"); }
void GXInvalidateVtxCache(void) { trap("GXInvalidateVtxCache"); }
void GXLoadNrmMtxIndx3x3(void) { trap("GXLoadNrmMtxIndx3x3"); }
void GXLoadPosMtxIndx(void) { trap("GXLoadPosMtxIndx"); }
void GXLoadTexMtxImm(void) { trap("GXLoadTexMtxImm"); }
void GXLoadTexObj(void) { trap("GXLoadTexObj"); }
void GXSetAlphaCompare(void) { trap("GXSetAlphaCompare"); }
void GXSetBlendMode(void) { trap("GXSetBlendMode"); }
void GXSetChanCtrl(void) { trap("GXSetChanCtrl"); }
void GXSetChanMatColor(void) { trap("GXSetChanMatColor"); }
void GXSetClipMode(void) { trap("GXSetClipMode"); }
void GXSetColorUpdate(void) { trap("GXSetColorUpdate"); }
void GXSetCoPlanar(void) { trap("GXSetCoPlanar"); }
void GXSetCullMode(void) { trap("GXSetCullMode"); }
void GXSetCurrentMtx(void) { trap("GXSetCurrentMtx"); }
void GXSetDither(void) { trap("GXSetDither"); }
void GXSetIndTexCoordScale(void) { trap("GXSetIndTexCoordScale"); }
void GXSetIndTexMtx(void) { trap("GXSetIndTexMtx"); }
void GXSetMisc(void) { trap("GXSetMisc"); }
void GXSetNumChans(void) { trap("GXSetNumChans"); }
void GXSetNumIndStages(void) { trap("GXSetNumIndStages"); }
void GXSetNumTevStages(void) { trap("GXSetNumTevStages"); }
void GXSetNumTexGens(void) { trap("GXSetNumTexGens"); }
void GXSetTevAlphaIn(void) { trap("GXSetTevAlphaIn"); }
void GXSetTevAlphaOp(void) { trap("GXSetTevAlphaOp"); }
void GXSetTevColorIn(void) { trap("GXSetTevColorIn"); }
void GXSetTevColorOp(void) { trap("GXSetTevColorOp"); }
void GXSetTevColorS10(void) { trap("GXSetTevColorS10"); }
void GXSetTevIndirect(void) { trap("GXSetTevIndirect"); }
void GXSetTevKColor(void) { trap("GXSetTevKColor"); }
void GXSetTevOrder(void) { trap("GXSetTevOrder"); }
void GXSetTevSwapMode(void) { trap("GXSetTevSwapMode"); }
void GXSetTevSwapModeTable(void) { trap("GXSetTevSwapModeTable"); }
void GXSetTexCoordGen2(void) { trap("GXSetTexCoordGen2"); }
void GXSetVtxAttrFmt(void) { trap("GXSetVtxAttrFmt"); }
void GXSetZMode(void) { trap("GXSetZMode"); }
int OSDisableInterrupts(void) { return 0; }
int OSRestoreInterrupts(int l) { return l; }
void DCFlushRange(void* p, unsigned n) { (void)p; (void)n; }
void DCStoreRange(void* p, unsigned n) { (void)p; (void)n; }
