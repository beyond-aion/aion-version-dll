#include "code_patch.h"
#include "module_load.h"
#include "mods_log.h"
#include "install_report.h"

// The renderer draws the shadow of the sun into a screen-sized mask in a pass of its own (CD3D9Renderer::EF_DrawPSSM): every object that
// receives a shadow is drawn once more against the depth the scene left, with the depth test less-or-equal. An object the scene placed
// many times at once (hardware geometry instancing) has its vertex shader build the clip matrix itself, view-projection (c0-c3) times
// the matrix of the copy from a vertex stream, one mul and three mads per row; the mask pass draws each copy alone with the same product
// made on the CPU. Made in that order without fusing, the two are the same to the bit (checked on the slab below: all 16 entries). But a
// GPU may fuse mul and add (DXVK makes a mad one fma by default; on NVIDIA its d3d9.longMad, a mul then an add, is fused all the same),
// and with world coordinates of thousands of metres against the camera's the products part in the last bits: z/w of the slab's vertices
// up to 3e-4 apart, the sign changing with the camera. Where the mask's depth came out behind the scene's, the test failed and the pixel
// read as sunlit. The lava at Geroch Caldera in Eltnen takes no shadow of its own, so a slab of rock in it carried the shadow of the
// bridge and of the player, and as the camera turned those went out for a frame (27 of 625 frames from the owner's second spot). A depth
// bias for the mask pass only narrowed it: slope -2 was enough from a low angle, from above it took a constant -0.00005 too.
//
// Now the renderer draws such objects one copy at a time, as it does when a device has no instancing: the scene's vertex shader gets
// the product made on the CPU and the depths agree (the slab drawn with the depth test equal kept all of the mask in every frame, against
// 13 frames losing most of it with instancing). No frame drops from either spot of the owner, without a bias, and frame times in a full
// part of Sanctum stay within the spread of the runs (5.86 ms against 5.76 and 5.88).
//
// The place: in FX_DrawShader_General, cmp [r_GeomInstancing], 0; mov r13, rdi; mov [rsp+..], rdi; mov r9d, 4; jz: the jz becomes a jmp.
// The variable is the one the console registers with the name (lea r8, var; lea rdx, "r_GeomInstancing"); 0xC36CAC in 4.8.

namespace {

struct Place {
    CodePatch jump;
};

Place Locate(HMODULE renderer) {
    Place place;
    static const char NAME[] = "r_GeomInstancing";
    const void* name = FindBytes(renderer, NAME, sizeof(NAME));
    BYTE* variable = nullptr;
    for (BYTE* lea : name ? FindAllLeasTo(renderer, name) : std::vector<BYTE*>()) {
        if (lea[0] == 0x48 && lea[1] == 0x8D && lea[2] == 0x15 && memcmp(lea - 7, "\x4C\x8D\x05", 3) == 0) {
            variable = ResolveRip(lea - 4, lea);
        }
    }
    if (!variable) {
        ModsLog("shadow mask instancing fix: no r_GeomInstancing variable");
        return place;
    }
    BYTE* test = nullptr;
    for (BYTE* p : FindAllPatterns(renderer, "83 3D ?? ?? ?? ?? 00 4C 8B EF 48 89 7C 24 ?? 41 B9 04 00 00 00 74")) {
        if (ResolveRip(p + 2, p + 7) != variable) {
            continue;
        }
        if (test) {
            ModsLog("shadow mask instancing fix: two tests");
            return place;
        }
        test = p;
    }
    if (!test) {
        ModsLog("shadow mask instancing fix: no test");
        return place;
    }
    static const BYTE JMP = 0xEB;
    place.jump = PlanPatch(test + 21, &JMP, 1);
    return place;
}

void Apply(const Place& place) {
    if (!place.jump) {
        ModsLog("shadow mask instancing fix: not found");
        return;
    }
    if (ApplyPatch(place.jump)) {
        ModsLog("shadow mask instancing fix: geometry instancing off at %p", place.jump.at);
    }
}

void InstallShadowMaskInstancingFix(HMODULE renderer) {
    InstallScope scope("shadow_mask_instancing_fix");
    LocateThenApply(renderer, Locate, Apply);
}

} // namespace

void InstallShadowMaskInstancingFixOnLoad() {
    OnModuleLoad(L"XRenderD3D9.dll", InstallShadowMaskInstancingFix, true);
}
