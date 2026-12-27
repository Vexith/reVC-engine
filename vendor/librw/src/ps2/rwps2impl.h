namespace rw {
namespace ps2 {

Raster *rasterCreate(Raster *raster);
uint8 *rasterLock(Raster*, int32 level, int32 lockMode);
void rasterUnlock(Raster*, int32 level);
uint8 *rasterLockPalette(Raster*, int32 lockMode);
void rasterUnlockPalette(Raster*);
int32 rasterNumLevels(Raster*);
bool32 imageFindRasterFormat(Image *img, int32 type,
	int32 *width, int32 *height, int32 *depth, int32 *format);
bool32 rasterFromImage(Raster *raster, Image *image);
Image *rasterToImage(Raster *raster);

void render3DIndexedTriangles(Im3DVertex *verts, int32 numVerts, uint16 *indices, int32 numIndices, Matrix *world, bool isTriStrip);
bool isSphereOccluded(float minX, float minY, float maxX, float maxY, float maxInvZ);
bool renderNativeMeshGenericPRS(InstanceData *inst, Matrix *world, RGBAf ambCol, V3d lightDir, RGBAf lightCol, RGBA matCol, bool isTriStrip, bool hasLight);
void ps2Im3DTransform(void *vertices, int32 numVertices, Matrix *world, uint32 flags);
void ps2Im3DRenderPrimitive(PrimitiveType primType);
void ps2Im3DRenderIndexedPrimitive(PrimitiveType primType, void *indices, int32 numIndices);
void ps2Im3DEnd(void);


}
}
