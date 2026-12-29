// modelprep's PC build: a disc material built by J3D's own material factory (the decomp's
// J3DMaterialFactory, compiled for the PC with the PC port's byte-order layer), which writes the very
// register commands the game's material display list holds. modelprep applies them to the shared TEV
// core's register file, so nothing about J3D's register packing is written twice.
#include <JSystem/J3D/J3DGraphLoader/J3DMaterialFactory.hpp>
#include <JSystem/J3D/J3DGraphBase/J3DMaterial.hpp>
#include <JSystem/J3D/J3DGraphBase/J3DPacket.hpp>
#include <JSystem/J3D/J3DGraphBase/J3DSys.hpp>
#include <JSystem/J3D/J3DGraphBase/J3DTexture.hpp>
#include <JSystem/J3D/J3DGraphLoader/J3DModelLoader.hpp>
#include <JSystem/JSupport.hpp>
#include <string.h>

extern "C" void modelprep_arena(int on);  // new_align.cpp: J3D's objects in a scratch arena

static J3DMatPacket* s_pkt;
static J3DTexture* s_tex;
static ResTIMG s_texRes[256];

// The model's texture table as J3D's loader builds it (readTexture), padded to 256 zeroed entries: a
// material's load writes register values from these headers and never reads texels. tex1: the TEX1
// section of a model already in host order (port_endian_j3d), or null.
extern "C" void modelprep_j3d_textures(const void* tex1) {
	memset(s_texRes, 0, sizeof s_texRes);
	unsigned num = 0;
	if (tex1) {
		const J3DTextureBlock* b = (const J3DTextureBlock*)tex1;
		num = b->mTextureNum < 256 ? b->mTextureNum : 256;
		memcpy(s_texRes, JSUConvertOffsetToPtr<ResTIMG>(b, b->mpTextureRes), num * sizeof(ResTIMG));
	}
	delete s_tex;
	s_tex = new J3DTexture(256, s_texRes);
	j3dSys.setTexture(s_tex);
}

// Material idx of the MAT3 section mat3 (host order), made with load flags `flags`, and its display
// list: *dl / *n until the next call. Returns 0 when the factory makes none.
extern "C" int modelprep_j3d_material_dl(const void* mat3, int idx, unsigned flags, const unsigned char** dl,
                                         unsigned* n) {
	if (!s_tex) modelprep_j3d_textures(nullptr);
	if (!s_pkt) {
		s_pkt = new J3DMatPacket;
		s_pkt->newDisplayList(0x4000);
	}
	j3dSys.setMatPacket(s_pkt);
	modelprep_arena(1);  // the material and its blocks: gone when the arena is reset
	J3DMaterialFactory f(*(const J3DMaterialBlock*)mat3);
	J3DMaterial* m = f.create(nullptr, idx, flags);
	if (m) m->makeDisplayList();
	modelprep_arena(0);
	if (!m) return 0;
	*dl = (const unsigned char*)s_pkt->getDisplayListObj()->getDisplayList(0);
	*n = s_pkt->getDisplayListObj()->getDisplayListSize();
	return 1;
}

// Material idx's texture coordinates' texgen matrices (J3DMaterial::setCurrentMtx's arguments: what
// J3DShape::draw then sends as the matrix-index registers' texture fields). Returns 0 when the factory
// makes none.
extern "C" int modelprep_j3d_material_texmtx(const void* mat3, int idx, unsigned flags, unsigned char out[8]) {
	if (!s_tex) modelprep_j3d_textures(nullptr);
	modelprep_arena(1);
	J3DMaterialFactory f(*(const J3DMaterialBlock*)mat3);
	J3DMaterial* m = f.create(nullptr, idx, flags);
	if (m)
		for (u32 i = 0; i < 8; i++) out[i] = m->getTexCoord(i)->getTexGenMtx();
	modelprep_arena(0);
	return m ? 1 : 0;
}
