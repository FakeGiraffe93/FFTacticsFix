#include <shlwapi.h>
#include <intrin.h>
#include <unordered_map>
#include <vector>
#include <filesystem>
#include "Memory.h"
#include "MinHook.h"
#include "ini.h"
#include "logger.h"
#include "config.h";

HMODULE GameModule = 0;
uintptr_t GameBase = 0;

mINI::INIStructure ConfigValues;
GameConfig Config;

const int BASE_WIDTH = 1920;
const int BASE_HEIGHT = 1080;
const float BASE_ASPECT = 16.0f / 9.0f;
const float ASPECT_EPSILON = 0.001f;
const float BASE_WORLD_WIDTH = 374.0f;
const float BASE_WORLD_HEIGHT = 240.0f;

int* FBO_W = 0;
int* FBO_H = 0;
float* InternalRenderScale = 0;
float* ClipScale = 0;
uint8_t* MenuState = 0;
uint8_t* MovieType = 0;
int8_t* MovieCurrentId = 0;
uint32_t* CurrentScript = 0;
uint32_t* SkipScriptFlag = 0;
int* m_iScreenW = 0;
int* m_iScreenH = 0;
int* gEventOrBattle = 0;
uintptr_t GraphicsManager = 0;

// Size the game's scene render targets were created with. The FBO size globals must never exceed this:
// the game samples the targets with FBO size / target size, so a larger FBO reads past their edge.
int SceneWidth = BASE_WIDTH;
int SceneHeight = BASE_HEIGHT;

std::unordered_map<int, int> ScriptVideoMap = 
{
    {6, 9}, // Ovelia's Abduction
    {60, 10}, // Blades of Grass
    {90, 11}, // Partings
    {138, 12}, // Reuinion with Delita
    {172, 13}, // Delita's Warning
    {255, 14}, // Ovelia and Delita
    {345, 15}, // Delita's Will
};

inline float GetAspectRatio()
{
    if (!m_iScreenW || !m_iScreenH || *m_iScreenW <= 0 || *m_iScreenH <= 0)
        return BASE_ASPECT;

    return (float)*m_iScreenW / (float)*m_iScreenH;
}

inline bool IsWiderThanBase()
{
    return GetAspectRatio() > BASE_ASPECT + ASPECT_EPSILON;
}

inline bool IsTallerThanBase()
{
    return GetAspectRatio() < BASE_ASPECT - ASPECT_EPSILON;
}

// How much wider / taller than 16:9 the screen is
inline float GetWidthScale()
{
    return IsWiderThanBase() ? GetAspectRatio() / BASE_ASPECT : 1.0f;
}

inline float GetHeightScale()
{
    return IsTallerThanBase() ? BASE_ASPECT / GetAspectRatio() : 1.0f;
}

inline int GetScaledFBOWidth(float renderScaleFactor)
{
    return (int)(BASE_WIDTH * GetWidthScale() * renderScaleFactor + 0.5f);
}

inline int GetScaledFBOHeight(float renderScaleFactor)
{
    return (int)(BASE_HEIGHT * GetHeightScale() * renderScaleFactor + 0.5f);
}

inline float GetRenderScaleFactor()
{
    return Config.RenderScale / 4.0f;
}

inline void SetFBOToSceneSize()
{
    *FBO_W = SceneWidth;
    *FBO_H = SceneHeight;
}

typedef __int64 __fastcall InitMovie_t();
InitMovie_t* InitMovie = 0;

typedef __int64 __fastcall InitScriptVM_t();
InitScriptVM_t* InitScriptVM;
__int64 __fastcall InitScriptVM_Hook()
{
    auto result = InitScriptVM();
    int scriptId = *CurrentScript;
    if (Config.PreferMovies && *MenuState == 0 && ScriptVideoMap.find(scriptId) != ScriptVideoMap.end())
    {
        *SkipScriptFlag = 1;
        *MovieCurrentId = ScriptVideoMap[scriptId];
        *MovieType = 0; // otherwise black screen after movie
        InitMovie();
    }
    return result;
}

typedef char __fastcall SetMovieId_t();
SetMovieId_t* SetMovieId;
char __fastcall SetMovieId_Hook()
{
    char movieId = SetMovieId();

    if (FBO_W && FBO_H)
    {
        float factor = Config.RenderScale / 4.0f;

        if (movieId > 0)
        {
            *FBO_W = factor < 1.0f ? BASE_WIDTH * factor : BASE_WIDTH;
            *FBO_H = factor < 1.0f ? BASE_HEIGHT * factor : BASE_HEIGHT;
        }
        else
        {
            SetFBOToSceneSize();
        }
    }

    return movieId;
}

// Part of the scene render targets the game draws to and then shows on screen
struct RenderSize
{
    int UsedWidth;  // internal size * scale
    int UsedHeight;
    int InternalWidth; // 374x240 in battle
    int InternalHeight;
};
RenderSize* CurrentRenderSize = 0;

// UsedWidth / UsedHeight as calculated by the game, for 16:9
int GameUsedWidth = 0;
int GameUsedHeight = 0;

// The game always shows a 16:9 part of the scene, stretched to the screen. Show as much more of it as the
// screen is wider or taller instead. This runs every frame because the game only sets the size when the
// scene changes, not when the screen does.
void ExtendRenderSize()
{
    if (!CurrentRenderSize || GameUsedWidth <= 0 || GameUsedHeight <= 0)
        return;

    int width = (int)(GameUsedWidth * GetWidthScale() + 0.5f);
    int height = (int)(GameUsedHeight * GetHeightScale() + 0.5f);

    // Never show more than the targets hold, for example while they wait to be resized
    CurrentRenderSize->UsedWidth = width < SceneWidth ? width : SceneWidth;
    CurrentRenderSize->UsedHeight = height < SceneHeight ? height : SceneHeight;
}

typedef void __fastcall CFFT_STATE__SetRenderSize_t(__int64 a1, int width, int height);
CFFT_STATE__SetRenderSize_t* CFFT_STATE__SetRenderSize;
void __fastcall CFFT_STATE__SetRenderSize_Hook(__int64 a1, int width, int height)
{
    SetFBOToSceneSize();

    *InternalRenderScale = (float)Config.RenderScale;

    CFFT_STATE__SetRenderSize(a1, width, height);

    *ClipScale = 1.0f * (*InternalRenderScale / 4.0);

    if (CurrentRenderSize)
    {
        GameUsedWidth = CurrentRenderSize->UsedWidth;
        GameUsedHeight = CurrentRenderSize->UsedHeight;
        ExtendRenderSize();
    }
}

typedef void __fastcall AddClipRect_t(int x, int y, int width, int height);
AddClipRect_t* AddClipRect;
void __fastcall AddClipRect_Hook(int x, int y, int width, int height)
{
    // Clip rectangles are in internal units. Extend those that cover the full 16:9 scene.
    if (CurrentRenderSize)
    {
        if (x <= 0 && x + width >= CurrentRenderSize->InternalWidth)
            width = (int)ceilf(width * GetWidthScale());
        if (y <= 0 && y + height >= CurrentRenderSize->InternalHeight)
            height = (int)ceilf(height * GetHeightScale());
    }

    AddClipRect(x, y, width, height);
}

// The gradient behind the battle map is a quad that ends at the right edge of a 16:9 scene
const size_t BACKDROP_QUAD_OFFSET = 0x1B0010;
const size_t BACKDROP_BUFFER_STRIDE = 0x1B3768;
const int BACKDROP_BUFFER_COUNT = 2;
const int BACKDROP_LEFT = 69; // the quad is drawn this far to the left of the scene

uint8_t* BackdropBuffers = 0;
typedef __int64 __fastcall InitBattleDrawBuffers_t();
InitBattleDrawBuffers_t* InitBattleDrawBuffers;
__int64 __fastcall InitBattleDrawBuffers_Hook()
{
    __int64 result = InitBattleDrawBuffers();

    // Its colors only change from top to bottom, so it can be wider than needed. The screen may still
    // become wider during the battle.
    int16_t right = (int16_t)(BACKDROP_LEFT + BASE_WORLD_WIDTH * 2);
    int16_t bottom = (int16_t)ceilf(BASE_WORLD_HEIGHT * GetHeightScale());

    for (int i = 0; i < BACKDROP_BUFFER_COUNT; ++i)
    {
        // x, y of the top left, top right, bottom left and bottom right corner, each followed by a color
        int16_t* corners = (int16_t*)(BackdropBuffers + i * BACKDROP_BUFFER_STRIDE + BACKDROP_QUAD_OFFSET);
        corners[4] = right;
        corners[9] = bottom;
        corners[12] = right;
        corners[13] = bottom;
    }

    return result;
}

struct GameTexture
{
    uint8_t Unknown0[0x18];
    uint32_t* Pixels;
    int OwnsPixels;
    int Width;
    int Height;
    int SourceBitsPerPixel;
    int Handle;
    int BitsPerPixel;
    int BufferWidth;
    int BufferHeight;
};
static_assert(offsetof(GameTexture, BufferHeight) == 0x3C);

typedef void __fastcall FreeMemory_t(void* memory, __int64 unused1, __int64 unused2);
FreeMemory_t* FreeMemory = 0;

typedef __int64 __fastcall UploadTexture_t(GameTexture* texture);
UploadTexture_t* UploadTexture;
uintptr_t FilterUploadReturnAddress = 0;

// The picture of the screen filter as loaded by the game
std::vector<uint32_t> FilterPicture;
int FilterPictureWidth = 0;
int FilterPictureHeight = 0;

// The picture is a fine pattern of dots that gets darker towards the edges. It is even in the middle, so that is
// where it can be made larger.
struct FilterMiddle
{
    int Start;
    int End;
};
constexpr FilterMiddle FILTER_MIDDLE_X = { 600, 1320 };
constexpr FilterMiddle FILTER_MIDDLE_Y = { 270, 810 };

// The dots repeat after this many pixels. A seam is only visible if it breaks the rhythm.
constexpr int FILTER_PATTERN_SIZE = 6;
static_assert((FILTER_MIDDLE_X.End - FILTER_MIDDLE_X.Start) % FILTER_PATTERN_SIZE == 0);
static_assert((FILTER_MIDDLE_Y.End - FILTER_MIDDLE_Y.Start) % FILTER_PATTERN_SIZE == 0);

// Which row or column of the picture to use for one of the scene. The middle is repeated if the scene is larger.
inline int GetFilterSource(int position, int sceneSize, int pictureSize, FilterMiddle middle)
{
    int added = sceneSize - pictureSize;

    if (added <= 0 || position < middle.End)
        return position;
    if (position < middle.End + added)
        return middle.Start + (position - middle.Start) % (middle.End - middle.Start);

    // Stay in the rhythm, at the cost of a few pixels at the far edge
    return position - (added + FILTER_PATTERN_SIZE - 1) / FILTER_PATTERN_SIZE * FILTER_PATTERN_SIZE;
}

// The game maps the filter picture to the scene pixel by pixel, but it only has 1920x1080 pixels and the scene
// is black where it ends. It can't be stretched, its pattern is too fine for that. Upload one that is as
// large as the scene instead.
void UploadFilterPicture(GameTexture* texture)
{
    std::vector<int> columns(SceneWidth);
    for (int x = 0; x < SceneWidth; ++x)
        columns[x] = GetFilterSource(x, SceneWidth, FilterPictureWidth, FILTER_MIDDLE_X);

    std::vector<uint32_t> pixels((size_t)SceneWidth * SceneHeight);
    uint32_t* target = pixels.data();
    for (int y = 0; y < SceneHeight; ++y)
    {
        const uint32_t* row = FilterPicture.data() + (size_t)GetFilterSource(y, SceneHeight, FilterPictureHeight, FILTER_MIDDLE_Y) * FilterPictureWidth;
        for (int x = 0; x < SceneWidth; ++x)
            *target++ = row[columns[x]];
    }

    texture->Pixels = pixels.data();
    texture->OwnsPixels = 0; // or the game would free them
    texture->Width = texture->BufferWidth = SceneWidth;
    texture->Height = texture->BufferHeight = SceneHeight;

    UploadTexture(texture);
    spdlog::info("Screen filter picture: {}x{}", SceneWidth, SceneHeight);
}

__int64 __fastcall UploadTexture_Hook(GameTexture* texture)
{
    if ((uintptr_t)_ReturnAddress() != FilterUploadReturnAddress || !texture->Pixels || texture->BitsPerPixel != 32 ||
        texture->BufferWidth < BASE_WIDTH || texture->BufferHeight < BASE_HEIGHT)
        return UploadTexture(texture);

    // The picture is in the top left corner of a larger buffer
    FilterPictureWidth = BASE_WIDTH;
    FilterPictureHeight = BASE_HEIGHT;
    FilterPicture.resize((size_t)FilterPictureWidth * FilterPictureHeight);
    for (int y = 0; y < FilterPictureHeight; ++y)
        memcpy(&FilterPicture[(size_t)y * FilterPictureWidth], texture->Pixels + (size_t)y * texture->BufferWidth, FilterPictureWidth * sizeof(uint32_t));

    if (texture->OwnsPixels)
        FreeMemory(texture->Pixels, 0, 0);

    UploadFilterPicture(texture);
    return 0;
}

typedef int* __fastcall CalculateViewportWithLetterboxing_t(int* a1, int a2, int a3, char a4);
CalculateViewportWithLetterboxing_t* CalculateViewportWithLetterboxing;
int* __fastcall CalculateViewportWithLetterboxing_Hook(int* outRect, int contentWidth, int contentHeight, char preserveWidth)
{
    float currentAspect = GetAspectRatio();

    if (!IsWiderThanBase() && !IsTallerThanBase())
        return CalculateViewportWithLetterboxing(outRect, contentWidth, contentHeight, preserveWidth);

    int screenWidth = *m_iScreenW;
    int screenHeight = *m_iScreenH;

    int scaledWidth;
    int scaledHeight;

    if (currentAspect > BASE_ASPECT)
    {
        float scale = (float)screenHeight / (float)contentHeight;
        scaledHeight = (int)((float)contentHeight * scale);
        scaledWidth = preserveWidth ? screenWidth : (int)((float)contentWidth * scale);
    }
    else
    {
        float scale = (float)screenWidth / (float)contentWidth;
        scaledWidth = (int)((float)contentWidth * scale);
        scaledHeight = preserveWidth ? screenHeight : (int)((float)contentHeight * scale);
    }

    int viewportX = (screenWidth - scaledWidth) / 2;
    int viewportY = (screenHeight - scaledHeight) / 2;

    outRect[0] = viewportX;
    outRect[1] = viewportY;
    outRect[2] = viewportX + scaledWidth;
    outRect[3] = viewportY + scaledHeight;

    return outRect;
}

typedef char __fastcall UILayerUpdate_t(__int64 layer);
UILayerUpdate_t* UILayerUpdate;
char __fastcall UILayerUpdate_Hook(__int64 layer)
{
    if (!IsWiderThanBase() && !IsTallerThanBase())
        return UILayerUpdate(layer);

    auto uiRenderer = *(__int64*)(*(uintptr_t*)GraphicsManager + 0x9430);
    auto firstLayer = *(__int64*)(uiRenderer + 0xD0);

    if (layer == firstLayer)
        return 0; // hide pillarbox

    return UILayerUpdate(layer);
}

typedef float* __fastcall SetupCameraCenter_t(__int64 a1, __int64 a2);
SetupCameraCenter_t* SetupCameraCenter;
float* __fastcall SetupCameraCenter_Hook(__int64 a1, __int64 a2)
{
    float currentAspect = GetAspectRatio();

    if (currentAspect > BASE_ASPECT + ASPECT_EPSILON)
    {
        float ratio = currentAspect / BASE_ASPECT;
        float adjustment = BASE_WORLD_WIDTH * 0.5f * (ratio - 1.0f);

        float originalX = *(float*)(a2 + 120);
        *(float*)(a2 + 120) = originalX + adjustment;
        float* result = SetupCameraCenter(a1, a2);
        *(float*)(a2 + 120) = originalX;
        return result;
    }
    else if (currentAspect < BASE_ASPECT - ASPECT_EPSILON)
    {
        float ratio = BASE_ASPECT / currentAspect;
        float adjustment = BASE_WORLD_HEIGHT * 0.5f * (ratio - 1.0f);

        float originalY = *(float*)(a2 + 124);
        *(float*)(a2 + 124) = originalY + adjustment;
        float* result = SetupCameraCenter(a1, a2);
        *(float*)(a2 + 124) = originalY;
        return result;
    }

    return SetupCameraCenter(a1, a2);
}

typedef void __fastcall WorldToScreen_t(float* a1, float* a2, float* a3);
WorldToScreen_t* WorldToScreen;
void __fastcall WorldToScreen_Hook(float* a1, float* a2, float* a3)
{
    WorldToScreen(a1, a2, a3);

    float factor = Config.RenderScale / 4.0f;
    float scaledBaseWidth = BASE_WIDTH * factor;
    float fboWidthDelta = (float)(*FBO_W) - scaledBaseWidth;
    float offsetWidth = (fboWidthDelta * -0.0975f) / factor;
    a2[0] = a2[0] + offsetWidth;

    float scaledBaseHeight = BASE_HEIGHT * factor;
    float fboHeightDelta = (float)(*FBO_H) - scaledBaseHeight;
    float offsetHeight = (fboHeightDelta * -0.1111f) / factor;
    a2[1] = a2[1] + offsetHeight;
}

typedef __int64 __fastcall SetScreenSize_t(__int64 a1, int width, int height);
SetScreenSize_t* SetScreenSize;
__int64 __fastcall SetScreenSize_Hook(__int64 a1, int width, int height)
{
    spdlog::info("SetScreenSize: {}x{}", width, height);

    // The scene render targets are resized to match at the start of a later frame, see UpdateFrame_Hook.
    return SetScreenSize(a1, width, height);
}

// The game creates its scene render targets once, in GX_Init, and never resizes them.
const int SCENE_TARGET_COUNT = 5;
const size_t SCENE_TARGET_STRIDE = 0x88;

// Post-processing (depth of field etc.) state inside the scene object. It keeps its own copy of the
// render target size and owns smaller buffers derived from it.
const size_t SCENE_EFFECTS_OFFSET = 0x24420;
const size_t EFFECTS_FILTER_TEXTURE_OFFSET = 0x10F0;
const size_t EFFECTS_WIDTH_OFFSET = 0x1160;
const size_t EFFECTS_HEIGHT_OFFSET = 0x1164;
const size_t EFFECTS_QUARTER_BUFFERS_OFFSET = 0xF00; // view, texture
const size_t EFFECTS_BLUR_BUFFERS_OFFSET = 0xFB0;    // 4 views, 4 textures
const int EFFECTS_QUARTER_BUFFER_COUNT = 2;
const int EFFECTS_BLUR_BUFFER_COUNT = 8;

// Frames a new window size has to stay the same before the targets are rebuilt, so that dragging
// a window border does not recreate them every frame.
const int RESIZE_SETTLE_FRAMES = 10;

typedef void __fastcall CreateSceneTarget_t(uint8_t* target, int index, __int64 unused1, __int64 unused2, int createDepth);
typedef void __fastcall ReleaseResource_t(void* resource);
typedef void __fastcall EffectsFunc_t(uint8_t* effects);

uint8_t* SceneTargets = 0;
uint8_t** SceneObject = 0;
CreateSceneTarget_t* CreateSceneTarget = 0;
ReleaseResource_t* ReleaseResource = 0;
EffectsFunc_t* CreateEffectsBuffers = 0;
EffectsFunc_t* UpdateEffectsOffsets = 0;

void ReleaseResources(void** resources, int count)
{
    for (int i = 0; i < count; ++i)
    {
        if (resources[i])
            ReleaseResource(resources[i]);
        resources[i] = nullptr;
    }
}

void ResizeSceneTargets()
{
    static int pendingWidth = 0;
    static int pendingHeight = 0;
    static int settledFrames = 0;

    // Zero while minimized
    if (*m_iScreenW <= 0 || *m_iScreenH <= 0)
        return;

    int width = GetScaledFBOWidth(GetRenderScaleFactor());
    int height = GetScaledFBOHeight(GetRenderScaleFactor());

    if (width == SceneWidth && height == SceneHeight)
    {
        settledFrames = 0;
        return;
    }

    if (width != pendingWidth || height != pendingHeight)
    {
        pendingWidth = width;
        pendingHeight = height;
        settledFrames = 0;
    }

    if (++settledFrames < RESIZE_SETTLE_FRAMES)
        return;

    settledFrames = 0;
    spdlog::info("Resizing scene render targets: {}x{} -> {}x{}", SceneWidth, SceneHeight, width, height);

    SceneWidth = width;
    SceneHeight = height;
    SetFBOToSceneSize();

    // Releases the old textures of each target first
    for (int i = 0; i < SCENE_TARGET_COUNT; ++i)
        CreateSceneTarget(SceneTargets + i * SCENE_TARGET_STRIDE, i, 0, 0, i == 0);
}

void ResizeSceneEffects()
{
    if (!*SceneObject)
        return;

    uint8_t* effects = *SceneObject + SCENE_EFFECTS_OFFSET;
    int* width = (int*)(effects + EFFECTS_WIDTH_OFFSET);
    int* height = (int*)(effects + EFFECTS_HEIGHT_OFFSET);

    if (*width <= 0 || *height <= 0 || (*width == SceneWidth && *height == SceneHeight))
        return;

    spdlog::info("Resizing scene effects: {}x{} -> {}x{}", *width, *height, SceneWidth, SceneHeight);

    *width = SceneWidth;
    *height = SceneHeight;

    ReleaseResources((void**)(effects + EFFECTS_QUARTER_BUFFERS_OFFSET), EFFECTS_QUARTER_BUFFER_COUNT);
    ReleaseResources((void**)(effects + EFFECTS_BLUR_BUFFERS_OFFSET), EFFECTS_BLUR_BUFFER_COUNT);
    CreateEffectsBuffers(effects);
    UpdateEffectsOffsets(effects);
}

// Table of all textures. The first entry is at index 1.
void*** TextureTable = 0;

void ResizeFilterPicture()
{
    if (!*SceneObject || !TextureTable || !*TextureTable || FilterPicture.empty())
        return;

    GameTexture* texture = (GameTexture*)(*SceneObject + SCENE_EFFECTS_OFFSET + EFFECTS_FILTER_TEXTURE_OFFSET);
    if (texture->Handle <= 0 || (texture->Width == SceneWidth && texture->Height == SceneHeight))
        return;

    ReleaseResources(*TextureTable + 1 + texture->Handle, 1);
    texture->Handle = 0;
    UploadFilterPicture(texture);
}

typedef __int64 __fastcall UpdateFrame_t(__int64 a1, __int64 a2, __int64 a3, __int64 a4);
UpdateFrame_t* UpdateFrame;
__int64 __fastcall UpdateFrame_Hook(__int64 a1, __int64 a2, __int64 a3, __int64 a4)
{
    // Before anything of the new frame is recorded
    ResizeSceneTargets();
    ResizeSceneEffects();
    ResizeFilterPicture();
    ExtendRenderSize();

    return UpdateFrame(a1, a2, a3, a4);
}

inline uintptr_t ResolveRelative(uintptr_t instruction, int displacementOffset, int instructionLength)
{
    return instruction + instructionLength + *(int32_t*)(instruction + displacementOffset);
}

void PatchSceneResize()
{
    uintptr_t sceneTargetsOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 8D 3D ?? ?? ?? ?? 8B C5 85 DB 8B D3 48 8B CF 0F 94 C0 89 44 24 20 E8");
    uintptr_t sceneObjectOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 8B 35 ?? ?? ?? ?? B9 00 10 00 00 0F 29 70 E8 83 CF FF");
    uintptr_t releaseResourceOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 89 5C 24 08 57 48 83 EC 20 48 8B F9 83 C8 FF F0 0F C1 41 0C 83 F8 01 75 4D");
    uintptr_t createEffectsBuffersOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 8B C4 48 89 58 10 48 89 70 18 48 89 78 20 55 41 56 41 57 48 8D 68 A1 48 81 EC 90 00 00 00 0F 29 70 D8");
    uintptr_t updateEffectsOffsetsOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 89 5C 24 10 F3 0F 10 1D ?? ?? ?? ?? 48 8B D1 33 C9 BB 00 00 80 3F");
    uintptr_t updateFrameOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 30 48 8B 05 ?? ?? ?? ?? 48 8B 1D ?? ?? ?? ?? 48 8B A8 88 04 00 00");

    if (FBO_W && FBO_H && m_iScreenW && m_iScreenH && sceneTargetsOffset && sceneObjectOffset && releaseResourceOffset &&
        createEffectsBuffersOffset && updateEffectsOffsetsOffset && updateFrameOffset)
    {
        SceneTargets = (uint8_t*)ResolveRelative(sceneTargetsOffset, 3, 7);
        CreateSceneTarget = (CreateSceneTarget_t*)ResolveRelative(sceneTargetsOffset + 23, 1, 5);
        SceneObject = (uint8_t**)ResolveRelative(sceneObjectOffset, 3, 7);
        ReleaseResource = (ReleaseResource_t*)releaseResourceOffset;
        CreateEffectsBuffers = (EffectsFunc_t*)createEffectsBuffersOffset;
        UpdateEffectsOffsets = (EffectsFunc_t*)updateEffectsOffsetsOffset;

        Memory::DetourFunction(updateFrameOffset, (LPVOID)UpdateFrame_Hook, (LPVOID*)&UpdateFrame);
    }
    else
    {
        spdlog::error("Failed to find scene resize offsets, changing resolution will require a restart");
    }

    spdlog::debug("sceneTargetsOffset: {:#x}", sceneTargetsOffset);
    spdlog::debug("sceneObjectOffset: {:#x}", sceneObjectOffset);
    spdlog::debug("releaseResourceOffset: {:#x}", releaseResourceOffset);
    spdlog::debug("createEffectsBuffersOffset: {:#x}", createEffectsBuffersOffset);
    spdlog::debug("updateEffectsOffsetsOffset: {:#x}", updateEffectsOffsetsOffset);
    spdlog::debug("updateFrameOffset: {:#x}", updateFrameOffset);
}

// Layers of the scene that stop at the edge of a 16:9 picture
void PatchSceneLayers()
{
    uintptr_t addClipRectOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 89 5C 24 18 55 56 57 41 56 41 57 48 83 EC 20 8B F2 8B D9 48 8D 54 24 58");
    uintptr_t initBattleDrawBuffersOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 8B C4 48 89 58 08 48 89 68 10 48 89 70 18 48 89 78 20 41 54 41 55 41 57 33 DB 48 8D 2D");
    uintptr_t filterUploadOffset = (uintptr_t)Memory::PatternScan(GameModule, "85 C0 75 08 49 8B CE E8 ?? ?? ?? ?? 8B 05 ?? ?? ?? ?? BA 01 00 00 00");
    uintptr_t freeMemoryOffset = (uintptr_t)Memory::PatternScan(GameModule, "45 33 C0 33 D2 E8 ?? ?? ?? ?? 83 63 20 00 48 83 63 18 00");
    uintptr_t textureTableOffset = (uintptr_t)Memory::PatternScan(GameModule, "44 8B 49 3C 44 8B 41 38 48 8B 0D ?? ?? ?? ?? 48 89 44 24 20");

    if (addClipRectOffset)
        Memory::DetourFunction(addClipRectOffset, (LPVOID)AddClipRect_Hook, (LPVOID*)&AddClipRect);

    if (initBattleDrawBuffersOffset)
    {
        BackdropBuffers = (uint8_t*)ResolveRelative(initBattleDrawBuffersOffset + 27, 3, 7);
        Memory::DetourFunction(initBattleDrawBuffersOffset, (LPVOID)InitBattleDrawBuffers_Hook, (LPVOID*)&InitBattleDrawBuffers);
    }

    if (filterUploadOffset && freeMemoryOffset && textureTableOffset)
    {
        TextureTable = (void***)ResolveRelative(textureTableOffset + 8, 3, 7);
        FreeMemory = (FreeMemory_t*)ResolveRelative(freeMemoryOffset + 5, 1, 5);
        FilterUploadReturnAddress = filterUploadOffset + 12;
        Memory::DetourFunction(ResolveRelative(filterUploadOffset + 7, 1, 5), (LPVOID)UploadTexture_Hook, (LPVOID*)&UploadTexture);
    }

    if (!addClipRectOffset || !initBattleDrawBuffersOffset || !filterUploadOffset || !freeMemoryOffset || !textureTableOffset)
        spdlog::error("Failed to find all scene layer offsets, parts of the scene may be cut off");

    spdlog::debug("addClipRectOffset: {:#x}", addClipRectOffset);
    spdlog::debug("initBattleDrawBuffersOffset: {:#x}", initBattleDrawBuffersOffset);
    spdlog::debug("filterUploadOffset: {:#x}", filterUploadOffset);
    spdlog::debug("freeMemoryOffset: {:#x}", freeMemoryOffset);
    spdlog::debug("textureTableOffset: {:#x}", textureTableOffset);
}

// Finds the screen size, and where GX_Init copies it from. The scene render targets are created
// inside GX_Init, so their size has to be known before it runs.
int* InitialScreenW = 0;
int* InitialScreenH = 0;
void FindScreenSize()
{
    uintptr_t screenWOffset = (uintptr_t)Memory::PatternScan(GameModule, "8B 05 ?? ?? ?? ?? BE 80 07 00 00 89 05");
    uintptr_t screenHOffset = (uintptr_t)Memory::PatternScan(GameModule, "8B 05 ?? ?? ?? ?? B9 E0 04 00 00 89 05");

    if (screenWOffset && screenHOffset)
    {
        InitialScreenW = (int*)ResolveRelative(screenWOffset, 2, 6);
        InitialScreenH = (int*)ResolveRelative(screenHOffset, 2, 6);
        m_iScreenW = (int*)ResolveRelative(screenWOffset + 11, 2, 6);
        m_iScreenH = (int*)ResolveRelative(screenHOffset + 11, 2, 6);
    }
    else
    {
        spdlog::error("Failed to find initial screen size offsets");
    }

    spdlog::debug("screenWOffset: {:#x}", screenWOffset);
    spdlog::debug("screenHOffset: {:#x}", screenHOffset);
}

void SetInitialSceneSize()
{
    if (!FBO_W || !FBO_H)
        return;

    if (InitialScreenW && InitialScreenH)
    {
        *m_iScreenW = *InitialScreenW;
        *m_iScreenH = *InitialScreenH;
    }

    SceneWidth = GetScaledFBOWidth(GetRenderScaleFactor());
    SceneHeight = GetScaledFBOHeight(GetRenderScaleFactor());
    SetFBOToSceneSize();

    spdlog::info("FBO: {}x{}", *FBO_W, *FBO_H);
}

void PatchResolution()
{
    uintptr_t fboOffset = (uintptr_t)Memory::PatternScan(GameModule, "C7 05 ?? ?? ?? ?? 38 04 00 00");
    uintptr_t resScaleOffset = (uintptr_t)Memory::PatternScan(GameModule, "0F 2F 05 ?? ?? ?? ?? 72 ?? 44 88 ?? 26");
    uintptr_t setRenderSizeOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 ?? ?? 48 89 58 08 48 89 ?? 10 ?? 48 83 EC ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 0F 29 78");
    uintptr_t clipScaleOffset = (uintptr_t)Memory::PatternScan(GameModule, "83 3D ?? ?? ?? ?? 07 C7 05 ?? ?? ?? ?? 00 00 80 3F");
    uintptr_t usedWidthOffset = (uintptr_t)Memory::PatternScan(GameModule, "89 05 ?? ?? ?? ?? F3 48 0F 2C C1 89 05 ?? ?? ?? ?? 48 8B 5C 24 60");

    if (fboOffset && resScaleOffset && setRenderSizeOffset && clipScaleOffset)
    {
        int32_t fboRelative = *(int32_t*)(fboOffset + 2);
        uintptr_t fboHAddress = fboOffset + 10 + fboRelative;

        FBO_W = (int*)(fboHAddress - 4);
        FBO_H = (int*)(fboHAddress);

        int32_t resScale_Relative = *(int32_t*)(resScaleOffset + 3);
        InternalRenderScale = (float*)(resScaleOffset + 7 + resScale_Relative);

        int32_t clipScaleRelative = *(int32_t*)(clipScaleOffset + 9);
        ClipScale = (float*)(clipScaleOffset + 7 + 10 + clipScaleRelative);

        DWORD oldProtect;
        VirtualProtect((LPVOID)(fboOffset - 0xA), 6, PAGE_EXECUTE_READWRITE, &oldProtect);
        memset((void*)(fboOffset - 0xA), 0x90, 6);

        VirtualProtect((LPVOID)(fboOffset), 0xA, PAGE_EXECUTE_READWRITE, &oldProtect);
        memset((void*)(fboOffset), 0x90, 0xA);

        VirtualProtect((LPVOID)(InternalRenderScale), 4, PAGE_READWRITE, &oldProtect);

        if (usedWidthOffset)
            CurrentRenderSize = (RenderSize*)ResolveRelative(usedWidthOffset, 2, 6);

        Memory::DetourFunction(setRenderSizeOffset, (LPVOID)CFFT_STATE__SetRenderSize_Hook, (LPVOID*)&CFFT_STATE__SetRenderSize);
    }

    spdlog::debug("fboOffset: {:#x}", fboOffset);
    spdlog::debug("resScaleOffset: {:#x}", resScaleOffset);
    spdlog::debug("setRenderSizeOffset: {:#x}", setRenderSizeOffset);
    spdlog::debug("clipScaleOffset: {:#x}", clipScaleOffset);
    spdlog::debug("usedWidthOffset: {:#x}", usedWidthOffset);
}

void PatchViewport()
{
    if (!m_iScreenW || !m_iScreenH)
        return;

    spdlog::info("Screen Dimensions: {}x{}", *m_iScreenW, *m_iScreenH);

    uintptr_t setupCamCenterOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 8B C4 55 48 8D 68");
    uintptr_t world2ScreenOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 8B C4 48 89 58 18 48 89 78 20 55 48 8D 68 ?? 48 81 EC ?? ?? ?? ?? 0F 29 70 ?? 0F 29 78 ?? 44 0F 29 40 ?? 44 0F 29 48 ??");
    uintptr_t calcViewportOffset = (uintptr_t)(Memory::PatternScan(GameModule, "89 78 20 41 56 41 57 48 8B 05") - 0x10);
    uintptr_t rightPlaneClipOffset = (uintptr_t)Memory::PatternScan(GameModule, "00 80 E2 43");
    uintptr_t leftPlaneClipOffset = (uintptr_t)Memory::PatternScan(GameModule, "00 00 6C 42 00 00 70 42");
    uintptr_t topPlaneClipOffset = (uintptr_t)Memory::PatternScan(GameModule, "00 00 7A 43");
    uintptr_t bottomPlaneClipOffset = (uintptr_t)Memory::PatternScan(GameModule, "00 00 20 C1 00 00 50 C1");
    uintptr_t layerUpdateOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 8B C4 55 53 56 57 48");
    uintptr_t graphicsManagerOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 8B 05 ?? ?? ?? ?? ?? 8B ?? 30 94 00 00");

    if (setupCamCenterOffset && world2ScreenOffset && calcViewportOffset && rightPlaneClipOffset &&
        leftPlaneClipOffset && layerUpdateOffset && graphicsManagerOffset)
    {
        DWORD oldProtect;
        VirtualProtect((LPVOID)(leftPlaneClipOffset), 4, PAGE_READWRITE, &oldProtect);
        VirtualProtect((LPVOID)(rightPlaneClipOffset), 4, PAGE_READWRITE, &oldProtect);

        *(float*)(leftPlaneClipOffset) = *(float*)(leftPlaneClipOffset) * -2;
        *(float*)(rightPlaneClipOffset) = *(float*)(rightPlaneClipOffset) * 2;

        if (topPlaneClipOffset && bottomPlaneClipOffset)
        {
            VirtualProtect((LPVOID)(topPlaneClipOffset), 4, PAGE_READWRITE, &oldProtect);
            VirtualProtect((LPVOID)(bottomPlaneClipOffset), 4, PAGE_READWRITE, &oldProtect);

            *(float*)(topPlaneClipOffset) = *(float*)(topPlaneClipOffset) * 10;
            *(float*)(bottomPlaneClipOffset) = *(float*)(bottomPlaneClipOffset) * 10;
        }

        GraphicsManager = (uintptr_t)(graphicsManagerOffset + *(int*)(graphicsManagerOffset + 3) + 7);

        Memory::DetourFunction(calcViewportOffset, (LPVOID)CalculateViewportWithLetterboxing_Hook, (LPVOID*)&CalculateViewportWithLetterboxing);
        Memory::DetourFunction(layerUpdateOffset, (LPVOID)UILayerUpdate_Hook, (LPVOID*)&UILayerUpdate);
        Memory::DetourFunction(setupCamCenterOffset, (LPVOID)SetupCameraCenter_Hook, (LPVOID*)&SetupCameraCenter);
        Memory::DetourFunction(world2ScreenOffset, (LPVOID)WorldToScreen_Hook, (LPVOID*)&WorldToScreen);
    }

    spdlog::debug("setupCamCenterOffset: {:#x}", setupCamCenterOffset);
    spdlog::debug("world2ScreenOffset: {:#x}", world2ScreenOffset);
    spdlog::debug("calcViewportOffset: {:#x}", calcViewportOffset);
    spdlog::debug("rightPlaneClipOffset: {:#x}", rightPlaneClipOffset);
    spdlog::debug("leftPlaneClipOffset: {:#x}", leftPlaneClipOffset);
    spdlog::debug("topPlaneClipOffset: {:#x}", topPlaneClipOffset);
    spdlog::debug("bottomPlaneClipOffset: {:#x}", bottomPlaneClipOffset);
    spdlog::debug("layerUpdateOffset: {:#x}", layerUpdateOffset);
    spdlog::debug("graphicsManagerOffset: {:#x}", GraphicsManager);
}

void ApplyPatches()
{
    uintptr_t movieCurrentOffset = (uintptr_t)Memory::PatternScan(GameModule, "0F B6 05 ?? ?? ?? ?? 3C FF 74 ??");

    if (movieCurrentOffset)
    {
        MovieCurrentId = (int8_t*)ResolveRelative(movieCurrentOffset, 3, 7);
        Memory::DetourFunction(movieCurrentOffset, (LPVOID)SetMovieId_Hook, (LPVOID*)&SetMovieId);
    }

    spdlog::debug("movieCurrentOffset: {:#x}", movieCurrentOffset);

    if (Config.DisableFilter)
    {
        uintptr_t grainFilterOffset = (uintptr_t)Memory::PatternScan(GameModule, "38 ?? A0 55 02 00");
        uintptr_t pauseMenuViewportResizeOffset = (uintptr_t)Memory::PatternScan(GameModule, "80 ?? B5 55 02 00 00");

        if (grainFilterOffset)
        {
            DWORD oldProtect;
            VirtualProtect((LPVOID)(grainFilterOffset), 6, PAGE_EXECUTE_READWRITE, &oldProtect);
            memset((void*)grainFilterOffset, 0x90, 6);
        }

        if (pauseMenuViewportResizeOffset)
        {
            DWORD oldProtect;
            VirtualProtect((LPVOID)(pauseMenuViewportResizeOffset), 7, PAGE_EXECUTE_READWRITE, &oldProtect);
            memset((void*)pauseMenuViewportResizeOffset, 0x90, 7);
        }

        spdlog::debug("grainFilterOffset: {:#x}", grainFilterOffset);
        spdlog::debug("pauseMenuViewportResizeOffset: {:#x}", pauseMenuViewportResizeOffset);
    }

    if (Config.PreferMovies)
    {
        uintptr_t initScriptVMOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 20 E8");
        uintptr_t menuStateOffset = (uintptr_t)Memory::PatternScan(GameModule, "F6 05 ?? ?? ?? ?? 08 0F 85 ?? ?? ?? ?? 8D 5D");
        uintptr_t movieTypeOffset = (uintptr_t)Memory::PatternScan(GameModule, "C7 05 ?? ?? ?? ?? 01 00 00 00 C7 05 ?? ?? ?? ?? 01 00 00 00 83 ?? 10 01");
        uintptr_t currentScriptOffset = (uintptr_t)Memory::PatternScan(GameModule, "81 3D ?? ?? ?? ?? 76 01 00 00");
        uintptr_t scriptSkipFlag = (uintptr_t)Memory::PatternScan(GameModule, "B8 20 00 00 00 44 89 05 ?? ?? ?? ??");
        uintptr_t initMovieOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 83 EC 30 ?? F6 89 74 24 40 E8 ?? ?? ?? ?? 39 35 ?? ?? ?? ?? 74 07");
        InitMovie = initMovieOffset ? (InitMovie_t*)(initMovieOffset - 0xB) : 0;

        if (initScriptVMOffset && menuStateOffset && movieTypeOffset && MovieCurrentId && currentScriptOffset && scriptSkipFlag && InitMovie)
        {
            int32_t menuStateOffsetRelative = *reinterpret_cast<int32_t*>((uint8_t*)(menuStateOffset + 19));
            MenuState = (uint8_t*)(menuStateOffset + 23) + menuStateOffsetRelative;

            uint8_t* movieTypeRelative = (uint8_t*)(movieTypeOffset + 12);
            int32_t movieTypeRelative32 = *reinterpret_cast<int32_t*>(movieTypeRelative);
            MovieType = (uint8_t*)(movieTypeRelative + 8 + movieTypeRelative32);

            CurrentScript = (uint32_t*)(currentScriptOffset + 10 + *reinterpret_cast<int32_t*>(currentScriptOffset + 2));
            SkipScriptFlag = (uint32_t*)(scriptSkipFlag + 12 + *reinterpret_cast<int32_t*>(scriptSkipFlag + 8));

            Memory::DetourFunction(initScriptVMOffset, (LPVOID)InitScriptVM_Hook, (LPVOID*)&InitScriptVM);
        }

        spdlog::debug("initMovieOffset: {:#x}", initMovieOffset);
        spdlog::debug("initScriptVMOffset: {:#x}", initScriptVMOffset);
        spdlog::debug("menuStateOffset: {:#x}", menuStateOffset);
        spdlog::debug("movieTypeOffset: {:#x}", menuStateOffset);
        spdlog::debug("currentScriptOffset: {:#x}", menuStateOffset);
        spdlog::debug("scriptSkipFlag: {:#x}", menuStateOffset);
    }
}

// The UI is made of panels with a tree of named nodes each, laid out on a 1920x1080 canvas that is centered on
// the screen. The parts of the battle HUD and the world map that belong to a side are moved out to the edge of the
// screen, and overlays that shade the whole canvas are stretched to the whole screen. Anything else stays: things
// that follow a unit (health bars, speech bubbles, damage) are already in the right place.
const size_t PANEL_PATH_OFFSET = 0x10;
const size_t PANEL_VISIBLE_OFFSET = 0x4A;
const size_t PANEL_COMPONENTS_OFFSET = 0x68; // begin and end of a list
const size_t COMPONENT_TYPE_OFFSET = 0x218;
const size_t COMPONENT_NODE_OFFSET = 0x110;
const int COMPONENT_TYPE_ROOT = 1;

struct UINode
{
    void* VTable;
    const char* Name;
    __int64 Id;
    UINode* Parent;
    UINode* Previous;
    UINode* Next;
    int Unknown;
    int Type;
    int X;
    int Y;
    int Width;
    int Height;
    int PivotX; // scaling keeps this point of the node in place
    int PivotY;
    float ScaleX;
    float ScaleY;
    uint8_t Unknown2[0x38];
    bool Visible;
    uint8_t Unknown3[0x3F];
    UINode* LastChild; // only for layers
    uint8_t Unknown4[0x58];
    uint8_t* Component; // only for references
};
static_assert(offsetof(UINode, X) == 0x38 && offsetof(UINode, PivotX) == 0x48);
static_assert(offsetof(UINode, ScaleX) == 0x50 && offsetof(UINode, Visible) == 0x90);
static_assert(offsetof(UINode, LastChild) == 0xD0 && offsetof(UINode, Component) == 0x130);

const int NODE_TYPE_LAYER = 1;
const int NODE_TYPE_REFERENCE = 12;

enum HudSide { HUD_LEFT = -1, HUD_RIGHT = 1 };

struct HudPart
{
    const char* Panel;
    const char* Node;
    HudSide Side;
};

const char* const BATTLE_PANEL = "battle/ffto_battle_main";
const char* const FORMATION_PANEL = "battle/ffto_battle_sortie_ver";
const char* const FORMATION_CONFIRM_PANEL = "battle/ffto_sortie_confirm";
const char* const WORLD_PANEL = "worldmap/worldmap_top_layer";
const char* const WORLD_LOCATION_PANEL = "worldmap/wm_location_info";
const char* const WORLD_TOWN_PANEL = "worldmap/worldmap_base_info";
const char* const WORLD_DUNGEON_PANEL = "worldmap/worldmap_deep_dungeon";
const char* const FOOTER_PANEL = "common/ffto_footer";
const char* const BATTLE_PANELS = "ui/ffto/battle/";
const char* const WORLD_PANELS = "ui/ffto/worldmap/";
const char* const UNIT_PANELS = "ui/ffto/unit/"; // full screen menus, also available in battle

const HudPart HudParts[] =
{
    {BATTLE_PANEL, "ATBar", HUD_LEFT}, // timeline
    {BATTLE_PANEL, "UnitInfoLeft", HUD_LEFT},
    {BATTLE_PANEL, "UnitInfoRight", HUD_RIGHT},
    {BATTLE_PANEL, "MapInfo", HUD_RIGHT}, // height
    {BATTLE_PANEL, "TextBoardSurvey", HUD_RIGHT},
    {FORMATION_PANEL, "Team", HUD_LEFT},
    {FORMATION_PANEL, "UnitInfoLeft", HUD_LEFT},
    {FORMATION_PANEL, "UnitInfoRight", HUD_RIGHT},
    {FORMATION_PANEL, "UnitList", HUD_RIGHT},
    {FORMATION_PANEL, "Carousel", HUD_RIGHT},
    {WORLD_PANEL, "Days", HUD_LEFT},
    {WORLD_PANEL, "Notice", HUD_RIGHT},
    {WORLD_PANEL, "Todo", HUD_RIGHT},
    {WORLD_PANEL, "Guide", HUD_RIGHT},
    {WORLD_PANEL, "TextBoardGuide", HUD_RIGHT},
    {WORLD_LOCATION_PANEL, "location_info", HUD_LEFT},
};

struct Overlay
{
    const char* Panel;
    const char* Node; // "A/B" is the node B in the component that A refers to
};

const Overlay Overlays[] =
{
    {FORMATION_PANEL, "Vignette"},
    {FORMATION_PANEL, "BGBlur"},
    {FORMATION_PANEL, "ComfirmWindow/Rect00"}, // shade behind the buttons at the bottom
    {FORMATION_CONFIRM_PANEL, "SortieConfirm/Black"},
    {WORLD_PANEL, "LayerVignette"},
    {WORLD_PANEL, "BaseMenu/Black"}, // list of locations
    {WORLD_PANEL, "ComfirmWindowAll/BGBlack"},
    {WORLD_TOWN_PANEL, "BaseInfo/Black"},
    {WORLD_DUNGEON_PANEL, "DeepDungeon/Black"},
};

typedef void __fastcall SetNodePosition_t(UINode* node, int x, int y);
SetNodePosition_t* SetNodePosition = 0;

typedef void __fastcall SetNodeScale_t(UINode* node, float x, float y);
SetNodeScale_t* SetNodeScale = 0;

struct MovedNode
{
    int GameX; // where the game wants it
    int X; // where it was moved to
};
std::unordered_map<UINode*, MovedNode> MovedNodes;

struct StretchedNode
{
    float GameScale;
    float Scale;
};
std::unordered_map<UINode*, StretchedNode> StretchedNodes;

// Distance between the side of the 16:9 canvas and the side of the screen, in canvas pixels
inline int GetSideWidth()
{
    if (!IsWiderThanBase())
        return 0;

    return (int)((GetAspectRatio() * BASE_HEIGHT - BASE_WIDTH) * 0.5f + 0.5f);
}

// Where the game wants the node, no matter if it was moved
int GetGameX(UINode* node)
{
    auto moved = MovedNodes.find(node);
    return moved != MovedNodes.end() && moved->second.X == node->X ? moved->second.GameX : node->X;
}

void MoveNode(UINode* node, int offset, HudSide side)
{
    int gameX = GetGameX(node);
    int x = gameX + offset * side;

    MovedNodes[node] = { gameX, x };
    SetNodePosition(node, x, node->Y);
}

// Stretches the node horizontally, away from the middle of the screen
void StretchNode(UINode* node, float factor)
{
    auto stretched = StretchedNodes.find(node);
    float gameScale = stretched != StretchedNodes.end() && stretched->second.Scale == node->ScaleX ? stretched->second.GameScale : node->ScaleX;

    SetNodeScale(node, gameScale * factor, node->ScaleY);
    StretchedNodes[node] = { gameScale, node->ScaleX };

    int middle = (int)BASE_WIDTH / 2;
    for (UINode* parent = node->Parent; parent; parent = parent->Parent)
        middle -= parent->X;

    int gameX = GetGameX(node);
    int x = middle - node->PivotX + (int)lroundf((gameX + node->PivotX - middle) * factor);

    MovedNodes[node] = { gameX, x };
    SetNodePosition(node, x, node->Y);
}

UINode* FindNode(UINode* node, std::string_view name, int depth = 4)
{
    if (node->Name && name == node->Name)
        return node;
    if (node->Type != NODE_TYPE_LAYER || depth == 0)
        return 0;

    for (UINode* child = node->LastChild; child; child = child->Previous)
        if (UINode* found = FindNode(child, name, depth - 1))
            return found;

    return 0;
}

UINode* FindOverlay(UINode* root, std::string_view path)
{
    size_t separator = path.find('/');
    UINode* node = FindNode(root, path.substr(0, separator));
    if (separator == std::string_view::npos || !node)
        return node;
    if (node->Type != NODE_TYPE_REFERENCE || !node->Component)
        return 0;

    return FindNode((UINode*)(node->Component + COMPONENT_NODE_OFFSET), path.substr(separator + 1));
}

UINode* GetRootNode(uint8_t* panel)
{
    uint8_t** component = *(uint8_t***)(panel + PANEL_COMPONENTS_OFFSET);
    uint8_t** end = *(uint8_t***)(panel + PANEL_COMPONENTS_OFFSET + 8);

    for (; component && component < end; ++component)
        if (*(int*)(*component + COMPONENT_TYPE_OFFSET) == COMPONENT_TYPE_ROOT)
            return (UINode*)(*component + COMPONENT_NODE_OFFSET);

    return 0;
}

// The game hides a part of the HUD by hiding the component that the node refers to
bool IsNodeShown(UINode* node)
{
    if (node->Type == NODE_TYPE_REFERENCE && node->Component && !((UINode*)(node->Component + COMPONENT_NODE_OFFSET))->Visible)
        return false;

    for (; node; node = node->Parent)
        if (!node->Visible)
            return false;

    return true;
}

inline const char* GetPanelPath(uint8_t* panel)
{
    const char* path = *(const char**)(panel + PANEL_PATH_OFFSET);
    return path ? path : "";
}

void AdjustUI(uint8_t** panels, uint8_t** end)
{
    int offset = Config.HudAtEdges ? GetSideWidth() : 0;
    float stretch = GetWidthScale();
    bool hudVisible = false;
    bool menuVisible = false;

    for (uint8_t** panel = panels; panel < end; ++panel)
    {
        const char* path = GetPanelPath(*panel);
        bool visible = *(bool*)(*panel + PANEL_VISIBLE_OFFSET);
        menuVisible |= visible && strstr(path, UNIT_PANELS);

        if (!strstr(path, BATTLE_PANELS) && !strstr(path, WORLD_PANELS))
            continue;

        UINode* root = GetRootNode(*panel);
        if (!root)
            continue;

        for (const HudPart& part : HudParts)
            if (strstr(path, part.Panel))
                if (UINode* node = FindNode(root, part.Node))
                {
                    MoveNode(node, offset, part.Side);
                    hudVisible |= visible && IsNodeShown(node);
                }

        for (const Overlay& overlay : Overlays)
            if (strstr(path, overlay.Panel))
                if (UINode* node = FindOverlay(root, overlay.Node))
                    StretchNode(node, stretch);
    }

    // The button guide at the bottom is shared by all screens. The others stay within 16:9, and so does their guide.
    // The panels of a battle remain loaded after it, so it has to be checked if a part of the HUD is really shown.
    if (!hudVisible || menuVisible)
        offset = 0;

    for (uint8_t** panel = panels; panel < end; ++panel)
    {
        if (!strstr(GetPanelPath(*panel), FOOTER_PANEL))
            continue;

        UINode* root = GetRootNode(*panel);
        UINode* guide = root ? FindNode(root, "guide_layer") : 0;
        if (!guide || guide->Type != NODE_TYPE_LAYER)
            continue;

        for (UINode* button = guide->LastChild; button; button = button->Previous)
            if (button->Name && strstr(button->Name, "button_guide"))
                MoveNode(button, offset, GetGameX(button) < BASE_WIDTH / 2 ? HUD_LEFT : HUD_RIGHT);
    }
}

// Runs once per frame, after the game has updated all panels and before their nodes are positioned on the screen
struct UICore
{
    uint8_t Unknown[0x10];
    uint8_t** Panels;
    uint8_t** PanelsEnd;
};

void UpdateMapCursorMargins();

typedef char __fastcall PrepareUI_t(UICore* core);
PrepareUI_t* PrepareUI;
char __fastcall PrepareUI_Hook(UICore* core)
{
    AdjustUI(core->Panels, core->PanelsEnd);
    UpdateMapCursorMargins();
    return PrepareUI(core);
}

void PatchUI()
{
    uintptr_t prepareUIOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 55 41 56 48 83 EC 60 48 8B F1 BA 01 00 00 00");
    uintptr_t setNodePositionOffset = (uintptr_t)Memory::PatternScan(GameModule, "39 51 38 75 06 44 39 41 3C 74 22 F6 81 8C 00 00 00 03");
    uintptr_t setNodeScaleOffset = (uintptr_t)Memory::PatternScan(GameModule, "F3 0F 10 41 50 F3 0F 10 1D ? ? ? ? F3 0F 5C C1 F3 0F 10 25 ? ? ? ?");

    if (prepareUIOffset && setNodePositionOffset && setNodeScaleOffset)
    {
        SetNodePosition = (SetNodePosition_t*)setNodePositionOffset;
        SetNodeScale = (SetNodeScale_t*)setNodeScaleOffset;
        Memory::DetourFunction(prepareUIOffset, (LPVOID)PrepareUI_Hook, (LPVOID*)&PrepareUI);
    }
    else
        spdlog::error("Failed to find the UI offsets, the UI will stay within 16:9");

    spdlog::debug("prepareUIOffset: {:#x}", prepareUIOffset);
    spdlog::debug("setNodePositionOffset: {:#x}", setNodePositionOffset);
    spdlog::debug("setNodeScaleOffset: {:#x}", setNodeScaleOffset);
}

// The world map can be scrolled until its edge is at the edge of the 16:9 canvas. A wider screen would then show
// black next to the map, so it has to stop earlier.
struct WorldMap
{
    uint8_t Unknown[0x960];
    float ScrollX; // 0 is the left edge of the map, everything else is negative
    float ScrollY;
    uint8_t Unknown2[0x20];
    float ScrollWidth; // how far it can be scrolled
    float ScrollHeight;
    uint8_t Unknown3[0x36C];
    float TargetScrollX;
    float TargetScrollY;
    uint8_t Unknown4[0xE];
    bool Scrolled;
};
static_assert(offsetof(WorldMap, ScrollX) == 0x960 && offsetof(WorldMap, ScrollWidth) == 0x988);
static_assert(offsetof(WorldMap, TargetScrollX) == 0xCFC && offsetof(WorldMap, Scrolled) == 0xD12);

float LimitMapScroll(WorldMap* map, float x)
{
    float side = (float)GetSideWidth();
    if (side <= 0)
        return x;

    float lowest = side - map->ScrollWidth;
    float highest = -side;

    return lowest < highest ? std::clamp(x, lowest, highest) : (lowest + highest) * 0.5f;
}

// Distance the cursor keeps from the left and right side of the 16:9 canvas. Negative on a wider screen, where the
// cursor has to go further out to reach the locations next to the edge of the map.
struct CursorMargins
{
    float Left;
    float Right;
};
const CursorMargins CURSOR_MARGINS = { 30.0f, 50.0f };
CursorMargins* MapCursorMargins = 0;

void UpdateMapCursorMargins()
{
    if (!MapCursorMargins)
        return;

    float side = (float)GetSideWidth();
    MapCursorMargins->Left = CURSOR_MARGINS.Left - side;
    MapCursorMargins->Right = CURSOR_MARGINS.Right - side;
}

// Memory that the game's code can address relative to itself
uint8_t* AllocateNearGame(size_t size)
{
    auto header = (PIMAGE_NT_HEADERS)((uint8_t*)GameModule + ((PIMAGE_DOS_HEADER)GameModule)->e_lfanew);
    uintptr_t start = ((uintptr_t)GameModule + header->OptionalHeader.SizeOfImage + 0xFFFF) & ~(uintptr_t)0xFFFF;

    for (uintptr_t address = start; address < (uintptr_t)GameModule + 0x70000000; address += 0x10000)
        if (void* memory = VirtualAlloc((void*)address, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
            return (uint8_t*)memory;

    return 0;
}

// The margins are constants that other code uses as well, so the instructions are pointed to a copy
void PatchMapCursorMargins(uintptr_t offset)
{
    uint8_t* memory = AllocateNearGame(sizeof(CursorMargins));
    if (!memory)
    {
        spdlog::error("Failed to allocate memory for the map cursor margins");
        return;
    }

    MapCursorMargins = (CursorMargins*)memory;
    UpdateMapCursorMargins();

    auto setOperand = [](uintptr_t operand, void* target) {
        DWORD oldProtect;
        VirtualProtect((void*)operand, sizeof(int32_t), PAGE_EXECUTE_READWRITE, &oldProtect);
        *(int32_t*)operand = (int32_t)((intptr_t)target - (intptr_t)(operand + sizeof(int32_t)));
        VirtualProtect((void*)operand, sizeof(int32_t), oldProtect, &oldProtect);
    };
    setOperand(offset + 0x10, &MapCursorMargins->Right);
    setOperand(offset + 0x28, &MapCursorMargins->Left);
}

// Calculates the scroll position that shows a location in the middle
typedef void __fastcall GetLocationScroll_t(WorldMap* map, float* scroll, int location);
GetLocationScroll_t* GetLocationScroll;
void __fastcall GetLocationScroll_Hook(WorldMap* map, float* scroll, int location)
{
    GetLocationScroll(map, scroll, location);
    scroll[0] = LimitMapScroll(map, scroll[0]);
}

// Tells if the map has to be scrolled for a location that is too close to the edge
typedef bool __fastcall IsScrollNeeded_t(WorldMap* map, int location);
IsScrollNeeded_t* IsScrollNeeded;
bool __fastcall IsScrollNeeded_Hook(WorldMap* map, int location)
{
    if (!IsScrollNeeded(map, location))
        return false;
    if (GetSideWidth() == 0)
        return true;

    float scroll[2];
    GetLocationScroll_Hook(map, scroll, location);
    return fabsf(scroll[0] - map->ScrollX) >= 1.0f || fabsf(scroll[1] - map->ScrollY) >= 1.0f;
}

// Scrolls the map directly
typedef bool __fastcall ScrollMap_t(WorldMap* map, const float* distance);
ScrollMap_t* ScrollMap;
bool __fastcall ScrollMap_Hook(WorldMap* map, const float* distance)
{
    float limited[2] = { LimitMapScroll(map, map->ScrollX + distance[0]) - map->ScrollX, distance[1] };
    return ScrollMap(map, limited);
}

// Scrolls the map while the cursor is close to the edge. What remains of the distance moves the cursor.
typedef bool __fastcall ScrollMapWithCursor_t(WorldMap* map, float* distance, const float* cursor, const int* margin);
ScrollMapWithCursor_t* ScrollMapWithCursor;
bool __fastcall ScrollMapWithCursor_Hook(WorldMap* map, float* distance, const float* cursor, const int* margin)
{
    float oldX = map->ScrollX;
    float oldY = map->ScrollY;
    bool scrolled = ScrollMapWithCursor(map, distance, cursor, margin);

    float x = LimitMapScroll(map, map->ScrollX);
    if (x != map->ScrollX)
    {
        distance[0] += x - map->ScrollX;
        map->ScrollX = x;
        scrolled = map->Scrolled = x != oldX || map->ScrollY != oldY;
    }

    return scrolled;
}

// Prepares scrolling to the place of an event
typedef void __fastcall PrepareEventScroll_t(WorldMap* map);
PrepareEventScroll_t* PrepareEventScroll;
void __fastcall PrepareEventScroll_Hook(WorldMap* map)
{
    PrepareEventScroll(map);
    map->TargetScrollX = LimitMapScroll(map, map->TargetScrollX);
}

void PatchWorldMap()
{
    uintptr_t getLocationScrollOffset = (uintptr_t)Memory::PatternScan(GameModule, "40 55 48 8B EC 48 83 EC 70 0F 29 74 24 60 0F 29 7C 24 50 48 8B 05 ? ? ? ?");
    uintptr_t isScrollNeededOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 8B C4 48 83 EC 68 0F 29 70 E8 44 8B C2 0F 29 78 D8");
    uintptr_t scrollMapOffset = (uintptr_t)Memory::PatternScan(GameModule, "4C 8B DC 48 83 EC 48 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 38");
    uintptr_t scrollMapWithCursorOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 89 5C 24 18 55 48 8B EC 48 83 EC 30 0F 29 74 24 20");
    uintptr_t prepareEventScrollOffset = (uintptr_t)Memory::PatternScan(GameModule, "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 55 48 8B EC 48 83 EC 40");

    uintptr_t cursorMarginsOffset = (uintptr_t)Memory::PatternScan(GameModule, "F3 0F 10 97 80 09 00 00 66 0F 6E C8 F3 0F 5C 15 ? ? ? ? 0F 5B C9 F3 0F 11 55 CC F3 0F 59 CB F3 0F 58 CD F3 0F 58 0D");

    if (getLocationScrollOffset && isScrollNeededOffset && scrollMapOffset && scrollMapWithCursorOffset && prepareEventScrollOffset && cursorMarginsOffset)
    {
        PatchMapCursorMargins(cursorMarginsOffset);
        Memory::DetourFunction(getLocationScrollOffset, (LPVOID)GetLocationScroll_Hook, (LPVOID*)&GetLocationScroll);
        Memory::DetourFunction(isScrollNeededOffset, (LPVOID)IsScrollNeeded_Hook, (LPVOID*)&IsScrollNeeded);
        Memory::DetourFunction(scrollMapOffset, (LPVOID)ScrollMap_Hook, (LPVOID*)&ScrollMap);
        Memory::DetourFunction(scrollMapWithCursorOffset, (LPVOID)ScrollMapWithCursor_Hook, (LPVOID*)&ScrollMapWithCursor);
        Memory::DetourFunction(prepareEventScrollOffset, (LPVOID)PrepareEventScroll_Hook, (LPVOID*)&PrepareEventScroll);
    }
    else
        spdlog::error("Failed to find the world map offsets, there can be black next to the map");

    spdlog::debug("getLocationScrollOffset: {:#x}", getLocationScrollOffset);
    spdlog::debug("isScrollNeededOffset: {:#x}", isScrollNeededOffset);
    spdlog::debug("scrollMapOffset: {:#x}", scrollMapOffset);
    spdlog::debug("scrollMapWithCursorOffset: {:#x}", scrollMapWithCursorOffset);
    spdlog::debug("prepareEventScrollOffset: {:#x}", prepareEventScrollOffset);
    spdlog::debug("cursorMarginsOffset: {:#x}", cursorMarginsOffset);
}

typedef void GX_Init_t();
GX_Init_t* GX_Init;
void GX_Init_Hook()
{
    // The game shuts graphics down and runs GX_Init again in some cases. The patches must only be applied
    // once: they change the code their own patterns look for, so a second scan would match other code.
    static bool patched = false;

    if (!patched)
    {
        FindScreenSize();
        PatchResolution();
    }

    SetInitialSceneSize();
    GX_Init();

    if (!patched)
    {
        PatchViewport();
        PatchSceneResize();
        PatchSceneLayers();
        PatchUI();
        PatchWorldMap();
        ApplyPatches();
    }

    patched = true;
}

void Init()
{
    spdlog::info("Installing hooks and applying patches...");

    MH_STATUS status = MH_Initialize();
    if (status != MH_OK)
    {
        spdlog::error("Failed to initialize MinHook, status: {}", (int)status);
        return;
    }

    uintptr_t gxInitOffset = (uintptr_t)(Memory::PatternScan(GameModule, "ED B9 30 18 00 00") - 0x3A);
    uintptr_t setScreenSizeOffset = (uintptr_t)(Memory::PatternScan(GameModule, "48 39 ?? 58 75") - 0xB);

    if (!gxInitOffset)
    {
        spdlog::error("Unable to find GX_Init!");
        return;
    }

    Memory::DetourFunction(gxInitOffset, (LPVOID)GX_Init_Hook, (LPVOID*)&GX_Init);

    if (!setScreenSizeOffset)
    {
        spdlog::error("Unable to find SetScreenSize!");
        return;
    }

    Memory::DetourFunction(setScreenSizeOffset, (LPVOID)SetScreenSize_Hook, (LPVOID*)&SetScreenSize);
}

void ReadConfig()
{
    std::string configPath = "scripts/FFTacticsFix.ini";
    mINI::INIFile ini(configPath);
    if (!ini.read(ConfigValues))
    {
        ConfigValues["Settings"]["PreferMovies"] = "0";
        ConfigValues["Settings"]["DisableFilter"] = "0";
        ConfigValues["Settings"]["RenderScale"] = "4";
        ConfigValues["Settings"]["HudAtEdges"] = "1";
        ini.generate(ConfigValues);
    }

    auto readConfigInt = [](const std::string& str, int defaultValue) -> int {
        if (str.empty()) return defaultValue;
        try { return std::stoi(str); }
        catch (...) { return defaultValue; }
    };

    Config.PreferMovies = readConfigInt(ConfigValues["Settings"]["PreferMovies"], 0);
    Config.DisableFilter = readConfigInt(ConfigValues["Settings"]["DisableFilter"], 0);
    Config.RenderScale = readConfigInt(ConfigValues["Settings"]["RenderScale"], 4);
    Config.HudAtEdges = readConfigInt(ConfigValues["Settings"]["HudAtEdges"], 1);
}

DWORD WINAPI MainThread(LPVOID lpParam)
{
    GameModule = GetModuleHandleA("FFT_enhanced.exe");
    GameBase = (uintptr_t)GameModule;

    if (GameModule == 0)
        return true;

    char exePath[_MAX_PATH] = { 0 };
    GetModuleFileNameA(GameModule, exePath, _MAX_PATH);
    char* filename = PathFindFileNameA(exePath);
    std::filesystem::path sExePath = exePath;

    if (strncmp(filename, "FFT_enhanced.exe", 16) != 0)
        return true;

    ReadConfig();

    if (!InitializeLogger(GameModule, sExePath))
        return true;

    Init();

    return true;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD  ul_reason_for_call, LPVOID lpReserved)
{
    switch (ul_reason_for_call)
    {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);
        CreateThread(NULL, NULL, MainThread, NULL, NULL, NULL);
        break;
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
    case DLL_PROCESS_DETACH:
        break;
    }
    return TRUE;
}

