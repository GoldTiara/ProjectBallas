// SPDX-License-Identifier: GPL-3.0-or-later
//
// Addresses and structure offsets of the game's renderer (SLUS-20946), found
// with --trace-frame. docs/ENGINE_MAP.md says how each was found and how sure
// it is. Names follow RenderWare 3.x where the layout matches it; the game's
// own functions get names for their role, since the disc has no symbols.
//
// Only numbers live here: no code or data from the game.
#pragma once
#include <cstdint>

namespace ballas::game::sa {

// Globals.
namespace var {
constexpr uint32_t kGp = 0x0066B870;  // the gp register the game's code runs with (the *Gp offsets below)
constexpr uint32_t kSceneWorld = 0x0066CA78;   // RpWorld* of the game's Scene
constexpr uint32_t kSceneCamera = 0x0066CA7C;  // RwCamera* the 3D scene is drawn with
// The DMA packet RenderWare builds: write pointer at gp + kPacketWriteGp. It
// fills one 8 KB half of the scratchpad (0x70000000) at a time, which DMA
// channel 8 copies out to main memory; VIF1 sends the result one frame later.
constexpr uint32_t kPacketWriteGp = 0x1080;
// Vehicle paint: the colour table (RwRGBA entries) and, at gp +
// kVehicleColoursGp, the four table indices of the vehicle being drawn
// (primary, secondary, tertiary, quaternary). The vehicle pipeline's mesh
// callback (0x500310) puts them in place of the materials' marker colours.
constexpr uint32_t kVehicleColourTable = 0x007B7EB0;
constexpr uint32_t kVehicleColoursGp = 0x09E4;
// Vehicle lights, in the same callback: materials whose texture is the
// lights texture (RwTexture* at gp + kVehicleLightsOffGp) carry marker
// colours for the front left, front right, rear left and rear right light
// (RGB FFAF00, 00FFC8, B9FF00, FF3C00). The callback makes them white, and
// for each light whose byte at gp + kVehicleLightsOnGp + i is set it uses
// the lit texture (gp + kVehicleLightsOnTextureGp) and surface properties
// with an ambient coefficient of 16 and no diffuse (kLitLightSurface), so
// the light shows at full brightness. A paint job texture (gp +
// kVehiclePaintJobGp) first replaces textures whose name starts with '#'.
constexpr uint32_t kVehicleLightsOffGp = 0x09CC;
constexpr uint32_t kVehicleLightsOnTextureGp = 0x09D0;
constexpr uint32_t kVehicleLightsOnGp = 0x09F0;
constexpr uint32_t kVehiclePaintJobGp = 0x09E8;
constexpr float kLitLightAmbient = 16.0f;
// The lights atomics are lit with (RpLight*, at gp + these): one ambient and
// one directional. The game sets their colours for each entity before it
// draws it; the skin pipeline's light setup (0x3A98C0) reads them.
constexpr uint32_t kAmbientLightGp = 0x00CC;
constexpr uint32_t kDirectionalLightGp = 0x00D0;
// More directional lights for the same entity (cutscenes light their actors
// and props with a few): their count at gp + 0xD4, the RpLight pointers in
// the array at kExtraLights. The light setup adds them after the first.
constexpr uint32_t kExtraLightCountGp = 0x00D4;
constexpr uint32_t kExtraLights = 0x00679BF0;
// The light setup's two flags (bytes at gp - 0x3510 and gp - 0x350C). The
// generic pipeline's setup (0x3A9B60) always uploads the lights and sets
// them to 0 and to whether the geometry is lit. The skinned pipelines' setup
// (0x3A9BA0) uploads them only when the first is set (0x3AAF60 sets it while
// the game renders its entity lists) or the second is clear, then sets them
// to 0 and 1; otherwise the vertex unit keeps the lights it last got.
constexpr uint32_t kLightsChangedGp = 0xFFFFCAF0;
constexpr uint32_t kLightsLoadedGp = 0xFFFFCAF4;
// gp - 0x2C4C: the offset in an RpMaterial of the vehicle pipeline's
// environment map plugin data (a pointer; 0 means the defaults at
// kEnvMapDefaults). The vehicle mesh callback (0x5073C0) reads it.
constexpr uint32_t kEnvMapPluginGp = 0xFFFFD3B4u;
constexpr uint32_t kEnvMapDefaults = 0x00865150;
// The building pipeline's colour constants, uploaded by its mesh callback
// (0x4CEF00) to VU memory 0x3CE and 0x3CF with every mesh: the day/night
// balance (float, gp + 0x1470: 0 by day, 1 at night, between around dawn
// and dusk) that blends each vertex's day and night prelight; one minus
// gp + 0xC4C (float), the weight of the night alpha; and an ambient colour
// (RGB bytes at gp - 0x2F80) added to every vertex, times the material's
// ambient coefficient. ENGINE_MAP.md has the VU program's formula.
constexpr uint32_t kNightBalanceGp = 0x1470;
constexpr uint32_t kDayAlphaGp = 0x0C4C;
constexpr uint32_t kBuildingAmbientGp = 0xFFFFD080u;
// The game's primitive batch (sprites, triangles; flushed by fn::kBatchFlush).
constexpr uint32_t kBatch = 0x00836CF0;
// The font's queue of strings (from 0x7C3100): the write pointer, which
// fn::kFontRender's read pointer (its s3) walks up to.
constexpr uint32_t kFontQueueWriteGp = 0xB08;
// The water's quad batch (ENGINE_MAP.md, "Water and plants"), drawn by
// fn::kQuadBatchRender.
constexpr uint32_t kWaterBatch = 0x0083D510;
// The plants (ENGINE_MAP.md, "Water and plants"): the DMA packet that loads
// their pipeline's vertex program (static, in the ELF's data), and the
// camera position the plants fade from.
constexpr uint32_t kPlantProgram = 0x005D2600;
constexpr uint32_t kPlantCamera = 0x00847590;
// The card table the last plant draw used (pointer), the plants' fade
// (squared distances, floats: fully drawn within the near one, gone at the
// far one) and the wind sway (float).
constexpr uint32_t kPlantTableGp = 0x1368;
constexpr uint32_t kPlantFadeNearGp = 0xFFFFCE5Cu;
constexpr uint32_t kPlantFadeFarGp = 0xFFFFCE58u;
constexpr uint32_t kPlantWindGp = 0x134C;
// Screen shape. 0x1130D0 sets the aspect ratio (float, gp + 0xFC) the
// camera is set up with (fn::kCameraSize): 16:9 when the options menu's
// widescreen flag (byte) is set, else 5:4 when the byte at 0x6FF0CD is set
// (it is in normal play), else 4:3. In widescreen the game still draws a
// 640x448 frame, squeezed for a TV that stretches it, with its HUD squeezed
// to match.
constexpr uint32_t kWidescreenFlag = 0x007004EF;
constexpr uint32_t kNarrowAspectFlag = 0x006FF0CD;
constexpr uint32_t kAspectRatioGp = 0x00FC;
// The time cycle's current values for the scene camera, recomputed every
// frame: the far plane and the distance where the fog starts (floats).
constexpr uint32_t kTxdPoolGp = 0x0F64;  // CTxdStore::ms_pTxdPool (CPool<TxdDef>*)
constexpr uint32_t kTimeCycleFarClip = 0x00707390;
constexpr uint32_t kTimeCycleFogStart = 0x00707394;
}  // namespace var

// Functions.
namespace fn {
// Frame.
constexpr uint32_t kRenderFrame = 0x00246C00;      // draws the 3D scene and effects once a frame
// Entity lists, in the order kRenderFrame calls them.
constexpr uint32_t kRenderListA = 0x0026F9B0;      // 10 entities a frame; calls kRenderEntity via 0x26FFE0
constexpr uint32_t kRenderListMain = 0x0026FB60;   // most entities; one 0x270050 call each
constexpr uint32_t kRenderFading = 0x0026FAA0;     // entities drawn late (alpha, fading), via 0x2927A0
constexpr uint32_t kRenderEntity = 0x002313C0;     // (entity): renders its atomic or clump
// RenderWare.
constexpr uint32_t kClumpRender = 0x00379518;           // RpClumpRender(clump)
constexpr uint32_t kAtomicDefaultRender = 0x00379218;   // AtomicDefaultRenderCallBack(atomic)
constexpr uint32_t kAtomicSyncFrame = 0x0038CAC8;       // the atomic's frame sync callback
constexpr uint32_t kPipelineExecute = 0x0036B878;       // RxPipelineExecute(pipeline, object, lock)
constexpr uint32_t kPS2AllNodeBody = 0x003912A8;        // runs the PS2All callbacks below
constexpr uint32_t kRenderStateSet = 0x0034FEF8;        // RwRenderStateSet(state, value)
constexpr uint32_t kIm3DTransform = 0x0036A410;         // RwIm3DTransform(vertices, count, matrix, flags)
constexpr uint32_t kIm3DRenderIndexed = 0x00369D28;     // RwIm3DRenderIndexedPrimitive(type, indices, count)
constexpr uint32_t kIm3DRender = 0x00369EB8;            // RwIm3DRenderPrimitive(type): the vertices in order
constexpr uint32_t kIm3DEnd = 0x0036A4B8;               // RwIm3DEnd()
constexpr uint32_t kTexCacheAccessRaster = 0x00369650;  // (raster, ...): uploads to GS memory, probable
// Immediate-mode drawing (ENGINE_MAP.md, "Immediate-mode drawing").
constexpr uint32_t kRenderSkyBackground = 0x002EDD70;  // the sky gradient, just before kRenderFrame
constexpr uint32_t kSceneEnd = 0x00246ED0;             // called right after kRenderFrame returns
constexpr uint32_t kBatchFlush = 0x003C5000;           // (batch): draws the game's primitive batch, empties it
constexpr uint32_t kPlantRender = 0x0048CA90;          // (records, count, cards or 0, 0): draws ground triangles' plants
constexpr uint32_t kQuadBatchRender = 0x003C6860;      // (elements, count, 0, primitive): draws a quad batch's elements
// Camera.
constexpr uint32_t kRwCameraSetViewWindow = 0x0033DB50;  // (camera, RwV2d*)
constexpr uint32_t kRwCameraSetFarClipPlane = 0x0033DD98;  // (camera, f12 distance)
// 2D (ENGINE_MAP.md, "HUD and 2D").
constexpr uint32_t kDrawHudAndText = 0x00246FC0;  // after the post effects: the HUD (0x2B00B0) and text
constexpr uint32_t kDrawHudAfterFade = 0x002472D0;  // later: 0x2B0340 (zone and vehicle names) and its text
constexpr uint32_t kIm2DRender = 0x00365540;       // (?, 0, vertices, count): 64-byte vertices, x and y in pixels
constexpr uint32_t kFontRender = 0x002A6090;  // draws the font's queue (read pointer in s3)
constexpr uint32_t kPrintChar = 0x002A5A30;   // (f12 x, f13 y, ...): adds a glyph to the 2D batch, culled off screen
// Parts of the HUD (called from 0x2B00B0 and 0x2B0340) that sit at a screen edge.
constexpr uint32_t kHudPlayerInfo = 0x002AB410;  // top right: weapon, clock, health, money
constexpr uint32_t kHudWanted = 0x002AA3E0;      // top right: the wanted level's stars
constexpr uint32_t kHudRadar = 0x002AC870;       // bottom left: the radar and its blips
constexpr uint32_t kHudHelpBox = 0x002ADF70;     // top left: the help message box
constexpr uint32_t kHudAreaName = 0x002ACEB0;    // bottom right: zone and vehicle names
constexpr uint32_t kCameraSize = 0x00111F50;  // (camera, rect, f12 tan of half the x view, f13 aspect)
// CCamera::CalculateDerivedValues(camera, mirrored): the frustum normals the
// game culls entities with (off::kCamFrustumNormals), from its field of view.
constexpr uint32_t kCameraDerivedValues = 0x0021EE10;
// Visibility-plugin render callbacks the game puts in RpAtomic::renderCallBack.
constexpr uint32_t kAtomicRenderVehicle = 0x00291050;   // probable (vehicles' pipeline)
constexpr uint32_t kAtomicRenderOther = 0x00291CA0;
}  // namespace fn

// RxPipeline objects (in the game's data) and their PS2All callbacks.
namespace pipe {
constexpr uint32_t kBuilding = 0x00C7A2FC;   // most world atomics; callbacks 0x4CF770 / 0x4CEF00 / 0x4CF760
constexpr uint32_t kVehicle = 0x00C7A1C4;    // callbacks 0x392408 / 0x500310 / 0x5002D0
constexpr uint32_t kSkinPed = 0x00C7A504;  // skinned peds: positions in 1/1024, normals, bone weights
// The building pipeline's twin (its mesh callback differs only in VU
// addresses and sizes): interiors and some objects; colours as buildings.
constexpr uint32_t kBuilding2 = 0x00C7A294;  // callbacks 0x4BFBC0 / 0x4BF380 / 0x4BFBB0
// RenderWare's own lit pipelines: rigid (cutscene props, some objects) and
// skinned (animated cutscene props). Both light with the lights at gp.
constexpr uint32_t kGeneric = 0x00C79D18;     // object setup 0x3A9DA0
constexpr uint32_t kSkinGeneric = 0x00C79CB0;  // object setup 0x3AA170
constexpr uint32_t kIm2D = 0x00C79CE4;
constexpr uint32_t kIm3DTriList = 0x00C79C48;
constexpr uint32_t kIm3DLineList = 0x00C79C7C;
}  // namespace pipe

// Offsets into RenderWare objects in guest memory (RW 3.x PS2 layout).
namespace off {
// CCamera (TheCamera at 0x6FF090; its IsSphereVisible is at 0x115350): the
// placeable's position at +0x04 (or its matrix at the pointer at +0x14, the
// position at +0x30 of it), the view matrix at +0x980 (right, up, at), and
// the frustum's four normals in camera space at +0xB00 (x right, y ahead,
// z up; 16 bytes each: left, right, bottom, top, the side ones
// (+-cos, -sin, 0) for half the horizontal field of view). They are
// rotated to world space at +0xB40 (+0xB80 for the mirror's view), with
// their distances (normal . position) at +0xBC0 (+0xBD0).
constexpr uint32_t kCamPosition = 0x04;
constexpr uint32_t kCamMatrixPtr = 0x14;
constexpr uint32_t kCamViewMatrix = 0x980;
constexpr uint32_t kCamFrustumNormals = 0xB00;
constexpr uint32_t kCamFrustumWorld = 0xB40;
constexpr uint32_t kCamFrustumWorldMirror = 0xB80;
constexpr uint32_t kCamFrustumDist = 0xBC0;
constexpr uint32_t kCamFrustumDistMirror = 0xBD0;
// RwObject header: type in the low byte of the first word (1 atomic, 2 clump, 0 frame).
// RpAtomic.
constexpr uint32_t kAtomicFrame = 0x04;            // RwFrame*
constexpr uint32_t kAtomicSync = 0x10;             // == fn::kAtomicSyncFrame
constexpr uint32_t kAtomicResEntry = 0x14;
constexpr uint32_t kAtomicGeometry = 0x18;         // RpGeometry*
constexpr uint32_t kAtomicBoundingSphere = 0x1C;   // centre xyz, radius (object space)
constexpr uint32_t kAtomicWorldSphere = 0x2C;
constexpr uint32_t kAtomicClump = 0x3C;
constexpr uint32_t kAtomicRenderCallBack = 0x48;
constexpr uint32_t kAtomicPipeline = 0x6C;         // RxPipeline*
constexpr uint32_t kAtomicHierarchy = 0x7C;        // RpHAnimHierarchy* of a skinned atomic (RpSkin plugin)
// RpHAnimHierarchy: flags, node count, then the nodes' matrices (RwMatrix,
// 64 bytes each). With flags 0x3000 and no 0x4000 they are world matrices.
constexpr uint32_t kHierarchyNumNodes = 0x04;
constexpr uint32_t kHierarchyMatrices = 0x08;
// RwCamera (object type 4).
constexpr uint32_t kCameraFrame = 0x04;            // its frame's LTM: right (points left on screen), up, at, position
constexpr uint32_t kCameraProjection = 0x14;       // 1 perspective, 2 parallel
constexpr uint32_t kCameraViewWindow = 0x68;       // half extents of the view at distance 1 (x, y)
constexpr uint32_t kCameraViewOffset = 0x78;
constexpr uint32_t kCameraNear = 0x80;
constexpr uint32_t kCameraFar = 0x84;
constexpr uint32_t kCameraFog = 0x88;              // distance where fog starts
constexpr uint32_t kCameraZScale = 0x8C;           // GS depth = zScale / view distance + zShift
constexpr uint32_t kCameraZShift = 0x90;
// RpLight: object type 3 in byte 0, its kind in byte 1 (1 directional,
// 2 ambient) and flags in byte 2 (1: lights atomics).
constexpr uint32_t kLightFrame = 0x04;             // RwFrame*: a directional light shines along its LTM's at
constexpr uint32_t kLightColour = 0x18;            // RGB floats (1.0 is full)
constexpr uint32_t kLightWorldLink = 0x34;         // its link in the world's light list
// RpWorld.
constexpr uint32_t kWorldLights = 0x3C;            // list head of its ambient and directional lights
// RwFrame.
constexpr uint32_t kFrameModelling = 0x10;         // RwMatrix (right, up, at, pos; 4 floats each)
constexpr uint32_t kFrameLTM = 0x50;               // world matrix
// RpGeometry.
constexpr uint32_t kGeometryFlags = 0x08;          // bit 24 (0x01000000): native PS2 data; 0x20: lit
constexpr uint32_t kGeometryNumTriangles = 0x10;
constexpr uint32_t kGeometryNumVertices = 0x14;
constexpr uint32_t kGeometryNumMorphTargets = 0x18;
constexpr uint32_t kGeometryNumTexCoordSets = 0x1C;
constexpr uint32_t kGeometryMaterials = 0x20;      // RpMaterial** then count
constexpr uint32_t kGeometryNumMaterials = 0x24;
constexpr uint32_t kGeometryMeshHeader = 0x54;
constexpr uint32_t kGeometryMorphTargets = 0x5C;
constexpr uint32_t kGeometryNativeData = 0x60;     // count, then one RwResEntry* per mesh
constexpr uint32_t kGeometrySkin = 0x64;           // RpSkin* (skin plugin)
// RpSkin: bone count, used bone count, used bone ids, then the inverse bind
// matrices (one RwMatrix per bone, geometry space to bone space).
constexpr uint32_t kSkinNumBones = 0x00;
constexpr uint32_t kSkinNumUsedBones = 0x04;
constexpr uint32_t kSkinUsedBones = 0x08;
constexpr uint32_t kSkinInverseBind = 0x0C;
// RpMeshHeader: flags (bit 0: triangle strips), mesh count (low 16 bits),
// total indices, then the meshes (indices, index count, material).
constexpr uint32_t kMeshHeaderCount = 0x04;
constexpr uint32_t kMeshHeaderMeshes = 0x10;
constexpr uint32_t kMeshSize = 12;
constexpr uint32_t kMeshMaterial = 0x08;
// RwResEntry (24 bytes, then the PS2 instance data: mesh count, 0, DMA templates).
constexpr uint32_t kResEntryOwner = 0x0C;
constexpr uint32_t kResEntryDestroyNotify = 0x14;  // 0x0038FE08 for instanced geometry
constexpr uint32_t kResEntryData = 0x18;
constexpr uint32_t kResEntryTemplate = 0x20;       // the mesh's DMA template
// RpMaterial.
constexpr uint32_t kMaterialTexture = 0x00;
constexpr uint32_t kMaterialColour = 0x04;         // RGBA8
constexpr uint32_t kMaterialPipeline = 0x08;
constexpr uint32_t kMaterialAmbient = 0x0C;        // surface properties: ambient, specular, diffuse
constexpr uint32_t kMaterialDiffuse = 0x14;
constexpr uint32_t kMaterialMatFX = 0x1C;          // the MatFX plugin's data, or 0
// MatFX data: the first effect's data, then its kind at +0x20 (2: an
// environment map: frame, texture, coefficient).
constexpr uint32_t kMatFXEnvTexture = 0x04;        // RwTexture*
constexpr uint32_t kMatFXEnvCoefficient = 0x08;    // float: how much of the map is added
constexpr uint32_t kMatFXType = 0x20;
// The vehicle pipeline's environment map data (see var::kEnvMapPluginGp):
// int8 scale x, y (1/8), int8 scroll x, y (1/8), uint8 shininess (1/255:
// how much of the reflection the car shows).
constexpr uint32_t kEnvMapScaleX = 0x00;
constexpr uint32_t kEnvMapScaleY = 0x01;
constexpr uint32_t kEnvMapShininess = 0x04;
// CTxdStore's pool (var::kTxdPoolGp): objects, flags (0x80: free), size;
// each entry is a dictionary, its reference count and parent, and the key
// of its name (CKeyGen, ENGINE_MAP.md "Textures").
constexpr uint32_t kPoolObjects = 0x00;
constexpr uint32_t kPoolFlags = 0x04;
constexpr uint32_t kPoolSize = 0x08;
constexpr uint8_t kPoolFree = 0x80;
constexpr uint32_t kTxdDefSize = 12;
constexpr uint32_t kTxdDefDictionary = 0x00;
constexpr uint32_t kTxdDefKey = 0x08;
// The game's primitive batch (var::kBatch): a count, elements from +0x10
// (at most 256, their size depending on the type) and the type.
constexpr uint32_t kBatchCount = 0x00;
constexpr uint32_t kBatchElements = 0x10;
constexpr uint32_t kBatchType = 0x6810;            // uint8
constexpr uint32_t kBatchMax = 256;
// Batch types 1 and 2: sprites, 40 bytes: world position, width, height,
// u0 v0 u1 v1 (u16, 4.12), RGBA8, cos and sin of the rotation.
constexpr uint32_t kSpriteSize = 40;
// Batch types 8 and 9: triangles, 60 bytes: three positions, three UV
// pairs (s16, 4.12), three RGBA8.
constexpr uint32_t kTriangleSize = 60;
// The water's quad batch (var::kWaterBatch): a count, 96-byte elements
// from +0x10 (at most 24) and the type. A type 2 or 3 element is a quad on
// the sea: x, y, width, height (floats); u, v at the (x, y) corner and the UV
// change across the quad; RGBA8 at +0x20; the heights at the corners
// (x, y), (x, y + h), (x + w, y + h), (x + w, y) at +0x30.
constexpr uint32_t kWaterBatchElements = 0x10;
constexpr uint32_t kWaterBatchType = 0x910;
constexpr uint32_t kWaterBatchMax = 24;
constexpr uint32_t kWaterQuadSize = 96;
constexpr uint32_t kWaterQuadUV = 0x10;
constexpr uint32_t kWaterQuadColour = 0x20;
constexpr uint32_t kWaterQuadHeights = 0x30;
// A plant record (fn::kPlantRender): a ground triangle's three corners
// (+0x00, +0x0C, +0x18), the model (u16, +0x24) and plant count (u16, +0x26,
// a multiple of 8), scale and its variation, an RGBA8 colour (+0x38), a seed
// (+0x3C), and more floats the program reads (+0x28 to +0x34, +0x40 to
// +0x50). The game batches at most 48.
constexpr uint32_t kPlantRecordSize = 84;
constexpr uint32_t kPlantBatchMax = 48;
// RwIm3DVertex (PS2): position, normal, RGBA8 at +0x0C, u, v.
constexpr uint32_t kIm3DVertexSize = 36;
constexpr uint32_t kIm3DVertexColour = 0x0C;
constexpr uint32_t kIm3DVertexU = 0x1C;
constexpr uint32_t kIm3DVertexV = 0x20;
// RwTexture.
constexpr uint32_t kTextureRaster = 0x00;
constexpr uint32_t kTextureDictionary = 0x04;       // RwTexDictionary* it was loaded into
constexpr uint32_t kTextureName = 0x10;            // char[32]
constexpr uint32_t kTextureMask = 0x30;            // char[32]
constexpr uint32_t kTextureFilterAddressing = 0x50;
// RwRaster (PS2).
constexpr uint32_t kRasterPixels = 0x04;
constexpr uint32_t kRasterPalette = 0x08;
constexpr uint32_t kRasterWidth = 0x0C;
constexpr uint32_t kRasterHeight = 0x10;
constexpr uint32_t kRasterDepth = 0x14;            // bits per pixel
constexpr uint32_t kRasterStride = 0x18;
// Upload packet: a count n at +0, then from +0x10 n pairs of DMA tags (cnt
// with BITBLTBUF, ref with the transfer), VIF DIRECT to the GIF.
constexpr uint32_t kRasterUpload = 0x24;
constexpr uint32_t kRasterTex0 = 0x3C;             // TEX0 (unaligned 64 bits): format; TBP/CBP where the cache last put it
constexpr uint32_t kRasterPaletteOffset = 0x44;    // the palette's GS offset from the texture, in blocks
}  // namespace off

}  // namespace ballas::game::sa
