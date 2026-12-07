// omwocc.dll - software occlusion culling for stock OpenMW (Windows x64).
//
// Injected into openmw.exe by omwocc-launcher.exe. Hooks four exported
// osgUtil::CullVisitor::apply overloads in osgUtil.dll with MinHook:
//
//   apply(osg::Transform&), apply(osg::Group&), apply(osg::Geode&)  -> occludee test
//   apply(osg::Drawable&)                                          -> occludee test + occluder capture
//
// Only the main scene camera (named "SceneCam" by OpenMW, see
// apps/openmw/mwrender/renderingmanager.cpp and components/misc/constants.hpp)
// is affected. Shadow, water reflection/refraction and other RTT cameras pass
// straight through.
//
// Per frame (main camera only):
//   1. First hook call of a new frame: clear the mask and rasterise the large
//      opaque static/terrain meshes captured during the previous frame, in
//      world space, using this frame's view-projection. (One frame of latency;
//      missing occluders only make culling less aggressive, never wrong.)
//   2. Every hooked node/drawable whose path is under an Object/Static/Actor/
//      Terrain/Groundcover mask is tested with a screen-space rect against the
//      mask. Occluded -> not traversed -> no draw call.
//   3. Large opaque drawables under a Static or Terrain mask are captured as
//      occluders for the next frame.
//
// Intel Masked Occlusion Culling (Apache 2.0) does the rasterising and testing.

#include <windows.h>

#include <osg/AlphaFunc>
#include <osg/Camera>
#include <osg/Drawable>
#include <osg/Geode>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Transform>
#include <osg/TriangleIndexFunctor>
#include <osg/Version>
#include <osg/observer_ptr>
#include <osgUtil/CullVisitor>

#include <MinHook.h>

#include "MaskedOcclusionCulling.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <share.h>
#include <intrin.h>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
    // ------------------------------------------------------------------
    // OpenMW node masks (apps/openmw/mwrender/vismask.hpp, commit 73765c58)
    // ------------------------------------------------------------------
    constexpr unsigned Mask_Effect = 1u << 1;
    constexpr unsigned Mask_Debug = 1u << 2;
    constexpr unsigned Mask_Actor = 1u << 3;
    constexpr unsigned Mask_Player = 1u << 4;
    constexpr unsigned Mask_Sky = 1u << 5;
    constexpr unsigned Mask_Water = 1u << 6;
    constexpr unsigned Mask_SimpleWater = 1u << 7;
    constexpr unsigned Mask_Terrain = 1u << 8;
    constexpr unsigned Mask_FirstPerson = 1u << 9;
    constexpr unsigned Mask_Object = 1u << 10;
    constexpr unsigned Mask_Static = 1u << 11;
    constexpr unsigned Mask_Groundcover = 1u << 20;

    constexpr unsigned kOccludeeMasks = Mask_Actor | Mask_Terrain | Mask_Object | Mask_Static | Mask_Groundcover;
    constexpr unsigned kOccluderMasks = Mask_Static | Mask_Terrain;
    constexpr unsigned kNeverTouchMasks
        = Mask_Player | Mask_FirstPerson | Mask_Sky | Mask_Water | Mask_SimpleWater | Mask_Debug | Mask_Effect;

    // ------------------------------------------------------------------
    // Config (omwocc.ini next to the DLL)
    // ------------------------------------------------------------------
    struct Config
    {
        bool enabled = true;
        int toggleKey = 0; // virtual-key code, 0 = none
        int maskWidth = 640;
        int maskHeight = 360;
        float occluderMinRadius = 256.f; // world units
        float occluderMinScreenRatio = 0.05f; // radius / distance
        int occluderMaxTriangles = 150000; // per frame budget
        int occluderMaxTrianglesPerMesh = 20000;
        float occludeeMinRadius = 16.f;
        float depthSlack = 64.f; // world units pulled towards the camera
        float nearClip = 4.f;
        bool cullBackfaces = true;
        int logIntervalSec = 10;
    } g_cfg;

    std::wstring g_dir;
    FILE* g_log = nullptr;

    void logf(const char* fmt, ...)
    {
        if (!g_log)
            return;
        SYSTEMTIME st;
        GetLocalTime(&st);
        fprintf(g_log, "[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
        va_list ap;
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fputc('\n', g_log);
        fflush(g_log);
    }

    int iniInt(const wchar_t* key, int def)
    {
        return (int)GetPrivateProfileIntW(L"Occlusion", key, def, (g_dir + L"\\omwocc.ini").c_str());
    }

    float iniFloat(const wchar_t* key, float def)
    {
        wchar_t buf[64];
        GetPrivateProfileStringW(L"Occlusion", key, L"", buf, 64, (g_dir + L"\\omwocc.ini").c_str());
        if (!buf[0])
            return def;
        return (float)_wtof(buf);
    }

    void loadConfig()
    {
        g_cfg.enabled = iniInt(L"Enabled", 1) != 0;
        g_cfg.toggleKey = iniInt(L"ToggleKey", 0);
        g_cfg.maskWidth = std::clamp(iniInt(L"MaskWidth", g_cfg.maskWidth), 64, 4096) & ~7;
        g_cfg.maskHeight = std::clamp(iniInt(L"MaskHeight", g_cfg.maskHeight), 32, 4096) & ~3;
        g_cfg.occluderMinRadius = iniFloat(L"OccluderMinRadius", g_cfg.occluderMinRadius);
        g_cfg.occluderMinScreenRatio = iniFloat(L"OccluderMinScreenRatio", g_cfg.occluderMinScreenRatio);
        g_cfg.occluderMaxTriangles = iniInt(L"OccluderMaxTriangles", g_cfg.occluderMaxTriangles);
        g_cfg.occluderMaxTrianglesPerMesh = iniInt(L"OccluderMaxTrianglesPerMesh", g_cfg.occluderMaxTrianglesPerMesh);
        g_cfg.occludeeMinRadius = iniFloat(L"OccludeeMinRadius", g_cfg.occludeeMinRadius);
        g_cfg.depthSlack = iniFloat(L"DepthSlack", g_cfg.depthSlack);
        g_cfg.nearClip = iniFloat(L"NearClip", g_cfg.nearClip);
        g_cfg.cullBackfaces = iniInt(L"CullBackfaces", 1) != 0;
        g_cfg.logIntervalSec = iniInt(L"LogIntervalSec", g_cfg.logIntervalSec);
    }

    // ------------------------------------------------------------------
    // Occluder mesh cache
    // ------------------------------------------------------------------
    struct MeshCache
    {
        osg::observer_ptr<const osg::Geometry> geom;
        unsigned revision = 0; // vertex array modified count when captured
        std::vector<float> verts; // xyz
        std::vector<unsigned> tris;
        bool usable = false;
    };

    struct TriCollector
    {
        std::vector<unsigned>* out = nullptr;
        void operator()(unsigned a, unsigned b, unsigned c)
        {
            out->push_back(a);
            out->push_back(b);
            out->push_back(c);
        }
    };

    std::unordered_map<const osg::Geometry*, std::unique_ptr<MeshCache>> g_meshCache;

    // Opaque check along the node path + drawable. Alpha-tested meshes (trees,
    // fences) must never be occluders: OpenMW's shader visitor turns
    // AlphaFunc into an "alphaRef" uniform (components/shader/shadervisitor.cpp).
    bool stateSetIsOpaque(const osg::StateSet* ss)
    {
        if (!ss)
            return true;
        if (ss->getRenderingHint() == osg::StateSet::TRANSPARENT_BIN)
            return false;
        if (ss->getMode(GL_BLEND) & osg::StateAttribute::ON)
            return false;
        if (ss->getAttribute(osg::StateAttribute::ALPHAFUNC))
        {
            auto* af = static_cast<const osg::AlphaFunc*>(ss->getAttribute(osg::StateAttribute::ALPHAFUNC));
            if (af->getFunction() != osg::AlphaFunc::ALWAYS)
                return false;
        }
        if (ss->getUniform("alphaRef"))
            return false;
        return true;
    }

    MeshCache* getMesh(const osg::Geometry* g)
    {
        auto it = g_meshCache.find(g);
        const osg::Array* va = g->getVertexArray();
        unsigned rev = va ? va->getModifiedCount() : 0;
        if (it != g_meshCache.end())
        {
            MeshCache* m = it->second.get();
            if (m->geom.get() == g && m->revision == rev)
                return m->usable ? m : nullptr;
            g_meshCache.erase(it);
        }
        auto m = std::make_unique<MeshCache>();
        m->geom = g;
        m->revision = rev;
        auto* v3 = dynamic_cast<const osg::Vec3Array*>(va);
        if (v3 && !v3->empty())
        {
            m->verts.resize(v3->size() * 3);
            std::memcpy(m->verts.data(), &(*v3)[0], v3->size() * sizeof(osg::Vec3f));
            osg::TriangleIndexFunctor<TriCollector> f;
            f.out = &m->tris;
            const_cast<osg::Geometry*>(g)->accept(f);
            const size_t nTris = m->tris.size() / 3;
            m->usable = nTris > 0 && nTris <= (size_t)g_cfg.occluderMaxTrianglesPerMesh;
        }
        MeshCache* raw = m.get();
        g_meshCache.emplace(g, std::move(m));
        return raw->usable ? raw : nullptr;
    }

    void pruneMeshCache()
    {
        for (auto it = g_meshCache.begin(); it != g_meshCache.end();)
        {
            if (!it->second->geom.valid())
                it = g_meshCache.erase(it);
            else
                ++it;
        }
    }

    // ------------------------------------------------------------------
    // Frame state
    // ------------------------------------------------------------------
    struct Occluder
    {
        MeshCache* mesh;
        osg::Matrixf world;
        float dist;
    };

    MaskedOcclusionCulling* g_moc = nullptr;
    const osg::Camera* g_mainCam = nullptr;
    std::unordered_map<const osg::Camera*, bool> g_camIsMain;
    unsigned g_frame = ~0u;
    bool g_active = false; // mask valid for this frame
    osg::Matrixd g_invView;
    std::vector<Occluder> g_capture; // filled this frame, rasterised next frame
    std::vector<Occluder> g_raster;

    struct Stats
    {
        unsigned long long frames = 0, tested = 0, occluded = 0, occluderTris = 0, occluders = 0;
        double rasterMs = 0;
    } g_stats;
    std::chrono::steady_clock::time_point g_lastLog = std::chrono::steady_clock::now();
    bool g_keyWasDown = false;

    // Diagnostics: proves the hooks are being called and shows which cameras
    // they see, independent of the main-camera match.
    unsigned long long g_calls[4] = {};
    unsigned long long g_callsSinceCheck = 0;
    std::chrono::steady_clock::time_point g_lastDiag = std::chrono::steady_clock::now();
    std::vector<std::pair<const osg::Camera*, std::string>> g_camsSeen;

    void noteCall(int which, osgUtil::CullVisitor* cv)
    {
        ++g_calls[which];
        if ((++g_callsSinceCheck & 1023) != 0)
            return;
        const osg::Camera* cam = cv->getCurrentCamera();
        bool known = false;
        for (auto& c : g_camsSeen)
            known |= c.first == cam;
        if (!known && g_camsSeen.size() < 32)
        {
            g_camsSeen.emplace_back(cam, cam ? cam->getName() : std::string("<null>"));
            logf("diag: camera seen %p name='%s' cullMask=0x%x renderOrder=%d", (const void*)cam,
                g_camsSeen.back().second.c_str(), cam ? cam->getCullMask() : 0u, cam ? (int)cam->getRenderOrder() : -1);
        }
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - g_lastDiag).count() >= 10.0)
        {
            logf("diag: hook calls transform=%llu group=%llu geode=%llu drawable=%llu, main camera %s", g_calls[0],
                g_calls[1], g_calls[2], g_calls[3], g_mainCam ? "matched" : "NOT matched");
            g_lastDiag = now;
        }
    }

    bool isMainCamera(const osg::Camera* cam)
    {
        if (!cam)
            return false;
        if (cam == g_mainCam)
            return true;
        auto it = g_camIsMain.find(cam);
        if (it != g_camIsMain.end())
            return it->second;
        // POTI's build leaves the viewer camera unnamed (0.1.2 diagnostics saw
        // only '', ReflectionCamera, RefractionCamera, ShadowCamera, SkyCamera).
        // So identify it by structure: the viewer's master camera owns a
        // graphics context, is not inside the scene graph (no parents) and
        // culls the 3D scene (Mask_Scene + Mask_Static + Mask_Terrain).
        constexpr unsigned kSceneBits = (1u << 14) | Mask_Static | Mask_Terrain;
        const std::string& name = cam->getName();
        bool main = name == "SceneCam"
            || (name.empty() && cam->getGraphicsContext() != nullptr && cam->getNumParents() == 0
                && (cam->getCullMask() & kSceneBits) == kSceneBits);
        g_camIsMain.emplace(cam, main);
        if (main)
        {
            g_mainCam = cam;
            logf("main scene camera found (%p) name='%s' cullMask=0x%x renderOrder=%d", (const void*)cam,
                name.c_str(), cam->getCullMask(), (int)cam->getRenderOrder());
        }
        return main;
    }

    void flushStats()
    {
        auto now = std::chrono::steady_clock::now();
        double sec = std::chrono::duration<double>(now - g_lastLog).count();
        if (g_cfg.logIntervalSec <= 0 || sec < g_cfg.logIntervalSec || g_stats.frames == 0)
            return;
        double f = (double)g_stats.frames;
        logf("%s | fps %.1f | per frame: tested %.0f, occluded %.0f (%.1f%%), occluders %.0f, occluder tris %.0f, "
             "raster %.3f ms",
            g_cfg.enabled ? "ON " : "OFF", f / sec, g_stats.tested / f, g_stats.occluded / f,
            g_stats.tested ? 100.0 * g_stats.occluded / g_stats.tested : 0.0, g_stats.occluders / f,
            g_stats.occluderTris / f, g_stats.rasterMs / f);
        g_stats = {};
        g_lastLog = now;
        pruneMeshCache();
        g_camIsMain.clear();
        g_mainCam = nullptr;
    }

    void beginFrame(osgUtil::CullVisitor* cv)
    {
        ++g_stats.frames;
        flushStats();

        if (g_cfg.toggleKey)
        {
            bool down = (GetAsyncKeyState(g_cfg.toggleKey) & 0x8000) != 0;
            if (down && !g_keyWasDown)
            {
                g_cfg.enabled = !g_cfg.enabled;
                logf("toggled %s by hotkey", g_cfg.enabled ? "ON" : "OFF");
            }
            g_keyWasDown = down;
        }

        g_raster.swap(g_capture);
        g_capture.clear();
        g_active = false;

        const osg::Camera* cam = cv->getCurrentCamera();
        g_invView = osg::Matrixd::inverse(cam->getViewMatrix());

        if (!g_cfg.enabled || !g_moc)
            return;

        // x/y/w of clip space depend only on FOV/aspect, not near/far, so the
        // camera's projection is fine even if OpenMW recomputes near/far later.
        const osg::Matrixf viewProj = osg::Matrixf(cam->getViewMatrix() * cam->getProjectionMatrix());

        auto t0 = std::chrono::steady_clock::now();
        g_moc->ClearBuffer();

        std::sort(g_raster.begin(), g_raster.end(), [](const Occluder& a, const Occluder& b) { return a.dist < b.dist; });
        long long budget = g_cfg.occluderMaxTriangles;
        const MaskedOcclusionCulling::VertexLayout layout(12, 4, 8);
        const auto winding
            = g_cfg.cullBackfaces ? MaskedOcclusionCulling::BACKFACE_CW : MaskedOcclusionCulling::BACKFACE_NONE;
        for (const Occluder& o : g_raster)
        {
            if (!o.mesh->geom.valid())
                continue;
            const int nTris = (int)(o.mesh->tris.size() / 3);
            if (nTris > budget)
                continue;
            budget -= nTris;
            const osg::Matrixf mvp = o.world * viewProj;
            g_moc->RenderTriangles(o.mesh->verts.data(), o.mesh->tris.data(), nTris, mvp.ptr(), winding,
                MaskedOcclusionCulling::CLIP_PLANE_ALL, layout);
            g_stats.occluderTris += nTris;
            ++g_stats.occluders;
        }
        g_raster.clear();
        g_stats.rasterMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        g_active = true;
    }

    unsigned pathMask(osgUtil::CullVisitor* cv)
    {
        unsigned m = 0;
        for (const osg::Node* n : cv->getNodePath())
            m |= n->getNodeMask();
        return m;
    }

    // Common entry: returns true if this call is for the main camera, and
    // starts a new frame when the frame number changed.
    bool enterMain(osgUtil::CullVisitor* cv)
    {
        if (!isMainCamera(cv->getCurrentCamera()))
            return false;
        const osg::FrameStamp* fs = cv->getFrameStamp();
        const unsigned frame = fs ? fs->getFrameNumber() : 0;
        if (frame != g_frame)
        {
            g_frame = frame;
            beginFrame(cv);
        }
        return true;
    }

    // Screen-rect test of a bounding sphere given in the current modelview space.
    bool isOccluded(osgUtil::CullVisitor* cv, const osg::BoundingSphere& bs)
    {
        if (!g_active || !bs.valid() || bs.radius() < g_cfg.occludeeMinRadius)
            return false;

        const osg::Matrixf mvp = osg::Matrixf(*cv->getModelViewMatrix()) * osg::Matrixf(*cv->getProjectionMatrix());
        const osg::Vec3f c = bs.center();
        const float r = bs.radius();

        float xmin = 1e30f, ymin = 1e30f, xmax = -1e30f, ymax = -1e30f, wmin = 1e30f;
        for (int i = 0; i < 8; ++i)
        {
            const osg::Vec3f p(c.x() + ((i & 1) ? r : -r), c.y() + ((i & 2) ? r : -r), c.z() + ((i & 4) ? r : -r));
            const osg::Vec4f clip = osg::Vec4f(p, 1.f) * mvp;
            if (clip.w() <= g_cfg.nearClip)
                return false; // crosses the near plane: camera is close to or inside it
            const float ix = clip.x() / clip.w(), iy = clip.y() / clip.w();
            xmin = std::min(xmin, ix);
            xmax = std::max(xmax, ix);
            ymin = std::min(ymin, iy);
            ymax = std::max(ymax, iy);
            wmin = std::min(wmin, clip.w());
        }
        wmin = std::max(g_cfg.nearClip, wmin - g_cfg.depthSlack);

        ++g_stats.tested;
        const auto res = g_moc->TestRect(xmin, ymin, xmax, ymax, wmin);
        if (res == MaskedOcclusionCulling::OCCLUDED)
        {
            ++g_stats.occluded;
            return true;
        }
        return false;
    }

    bool shouldTest(osgUtil::CullVisitor* cv, const osg::Node& node)
    {
        const unsigned m = pathMask(cv) | node.getNodeMask();
        return (m & kOccludeeMasks) && !(m & kNeverTouchMasks);
    }

    void maybeCapture(osgUtil::CullVisitor* cv, osg::Drawable& d)
    {
        if (!g_cfg.enabled)
            return;
        const osg::Geometry* g = d.asGeometry();
        if (!g)
            return;
        const osg::BoundingSphere& bs = d.getBound();
        if (!bs.valid() || bs.radius() < g_cfg.occluderMinRadius)
            return;

        const unsigned m = pathMask(cv) | d.getNodeMask();
        if (!(m & kOccluderMasks) || (m & (kNeverTouchMasks | Mask_Actor | Mask_Object)))
            return;

        const osg::Matrixd mv(*cv->getModelViewMatrix());
        const float dist = std::max(1.f, (bs.center() * osg::Matrixf(mv)).length());
        if (bs.radius() / dist < g_cfg.occluderMinScreenRatio)
            return;

        if (!stateSetIsOpaque(d.getStateSet()))
            return;
        for (const osg::Node* n : cv->getNodePath())
            if (!stateSetIsOpaque(n->getStateSet()))
                return;

        MeshCache* mesh = getMesh(g);
        if (!mesh)
            return;
        g_capture.push_back({ mesh, osg::Matrixf(mv * g_invView), dist });
    }

    // ------------------------------------------------------------------
    // Hooks
    // ------------------------------------------------------------------
    using ApplyTransformFn = void (*)(osgUtil::CullVisitor*, osg::Transform&);
    using ApplyGroupFn = void (*)(osgUtil::CullVisitor*, osg::Group&);
    using ApplyGeodeFn = void (*)(osgUtil::CullVisitor*, osg::Geode&);
    using ApplyDrawableFn = void (*)(osgUtil::CullVisitor*, osg::Drawable&);

    ApplyTransformFn o_applyTransform = nullptr;
    ApplyGroupFn o_applyGroup = nullptr;
    ApplyGeodeFn o_applyGeode = nullptr;
    ApplyDrawableFn o_applyDrawable = nullptr;

    void h_applyTransform(osgUtil::CullVisitor* cv, osg::Transform& n)
    {
        noteCall(0, cv);
        if (enterMain(cv) && shouldTest(cv, n) && isOccluded(cv, n.getBound()))
            return;
        o_applyTransform(cv, n);
    }

    void h_applyGroup(osgUtil::CullVisitor* cv, osg::Group& n)
    {
        noteCall(1, cv);
        if (enterMain(cv) && shouldTest(cv, n) && isOccluded(cv, n.getBound()))
            return;
        o_applyGroup(cv, n);
    }

    void h_applyGeode(osgUtil::CullVisitor* cv, osg::Geode& n)
    {
        noteCall(2, cv);
        if (enterMain(cv) && shouldTest(cv, n) && isOccluded(cv, n.getBound()))
            return;
        o_applyGeode(cv, n);
    }

    void h_applyDrawable(osgUtil::CullVisitor* cv, osg::Drawable& d)
    {
        noteCall(3, cv);
        if (enterMain(cv))
        {
            if (shouldTest(cv, d) && isOccluded(cv, d.getBound()))
                return;
            maybeCapture(cv, d);
        }
        o_applyDrawable(cv, d);
    }

    // Mangled names verified against POTI's osgUtil.dll (OSG 3.6.5, vc143).
    struct HookDef
    {
        const char* name;
        void* detour;
        void** original;
    };

    bool installHooks()
    {
        HMODULE osgUtil = GetModuleHandleW(L"osgUtil.dll");
        if (!osgUtil)
        {
            logf("osgUtil.dll is not loaded in this process; nothing hooked");
            return false;
        }
        if (MH_Initialize() != MH_OK)
        {
            logf("MH_Initialize failed");
            return false;
        }
        const HookDef hooks[] = {
            { "?apply@CullVisitor@osgUtil@@UEAAXAEAVTransform@osg@@@Z", (void*)&h_applyTransform,
                (void**)&o_applyTransform },
            { "?apply@CullVisitor@osgUtil@@UEAAXAEAVGroup@osg@@@Z", (void*)&h_applyGroup, (void**)&o_applyGroup },
            { "?apply@CullVisitor@osgUtil@@UEAAXAEAVGeode@osg@@@Z", (void*)&h_applyGeode, (void**)&o_applyGeode },
            { "?apply@CullVisitor@osgUtil@@UEAAXAEAVDrawable@osg@@@Z", (void*)&h_applyDrawable,
                (void**)&o_applyDrawable },
        };
        // The linker can fold identical functions into one address (in POTI's
        // osgUtil.dll, apply(Geode&) and apply(Group&) share 0xd3b0). Hook each
        // address once; the Group detour then also covers Geode, since a Geode
        // is a Group.
        std::vector<void*> done;
        for (const HookDef& h : hooks)
        {
            void* target = (void*)GetProcAddress(osgUtil, h.name);
            if (!target)
            {
                logf("export not found: %s", h.name);
                return false;
            }
            if (std::find(done.begin(), done.end(), target) != done.end())
            {
                logf("skipped %s: same address as an earlier hook (%p)", h.name, target);
                continue;
            }
            const MH_STATUS st = MH_CreateHook(target, h.detour, h.original);
            if (st != MH_OK)
            {
                logf("MH_CreateHook failed (%d): %s", (int)st, h.name);
                return false;
            }
            done.push_back(target);
            logf("hooked %s at %p", h.name, target);
        }
        if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK)
        {
            logf("MH_EnableHook failed");
            return false;
        }
        return true;
    }

    bool cpuHasAvx2()
    {
        int r[4];
        __cpuid(r, 0);
        if (r[0] < 7)
            return false;
        __cpuidex(r, 7, 0);
        return (r[1] & (1 << 5)) != 0;
    }

    void init(HMODULE self)
    {
        wchar_t buf[MAX_PATH * 4];
        DWORD n = GetModuleFileNameW(self, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
        g_dir.assign(buf, n);
        g_dir = g_dir.substr(0, g_dir.find_last_of(L"\\/"));
        g_log = _wfsopen((g_dir + L"\\omwocc.log").c_str(), L"w", _SH_DENYNO); // readable while the game runs

        loadConfig();
        logf("omwocc %s loaded. Built against OSG %d.%d.%d, running OSG %s", OMWOCC_VERSION, OPENSCENEGRAPH_MAJOR_VERSION,
            OPENSCENEGRAPH_MINOR_VERSION, OPENSCENEGRAPH_PATCH_VERSION, osgGetVersion());
        logf("config: enabled=%d mask=%dx%d occluderMinRadius=%.0f maxTris=%d slack=%.0f", g_cfg.enabled,
            g_cfg.maskWidth, g_cfg.maskHeight, g_cfg.occluderMinRadius, g_cfg.occluderMaxTriangles, g_cfg.depthSlack);

        g_moc = MaskedOcclusionCulling::Create(cpuHasAvx2() ? MaskedOcclusionCulling::AVX2 : MaskedOcclusionCulling::SSE41);
        if (!g_moc)
        {
            logf("MaskedOcclusionCulling::Create failed; culling disabled");
            return;
        }
        g_moc->SetResolution(g_cfg.maskWidth, g_cfg.maskHeight);
        g_moc->SetNearClipPlane(g_cfg.nearClip);
        logf("MOC implementation: %d (0=SSE2 1=SSE41 2=AVX2 3=AVX512)", (int)g_moc->GetImplementation());

        if (installHooks())
            logf("hooks installed");
        else
            logf("hooks NOT installed; OpenMW runs unmodified");
    }
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(inst);
        init(inst);
    }
    return TRUE;
}
