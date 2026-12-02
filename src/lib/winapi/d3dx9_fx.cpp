// ID3DXEffect of d3dx9_30 for Carbon: compiled effects (fx_2_0, tag 0xFEFF0901) read from NFSC.exe's RCDATA
// resources (IDI_*_FX). Parameters, annotations, techniques and passes are real: the game gets handles, sets and
// reads values, and walks techniques and passes. The shaders inside (vertex and pixel bytecode) are kept for the
// renderer; drawing with them is the next step (docs/STATUS.md, milestone 3).
//
// The fx_2_0 layout and the interface order follow the NFS Carbon macOS port's kit/dx/d3dx9.cpp
// (github.com/vasist15-source/nfs-carbon-mac, MIT), which follows Wine's d3dx9 effect.c.

#include <winapi/d3d9_internal.h>
#include <winapi/kernel32.h>
#include <platform/config.h>
#include <platform/log.h>
#include "crt.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace win32 { namespace d3d9
{

namespace
{

using x86::reg32;

const reg32 E_NOTIMPL_ = 0x80004001;

enum : uint32_t { ClassScalar, ClassVector, ClassMatrixRows, ClassMatrixColumns, ClassObject, ClassStruct };
enum : uint32_t
{
    TypeBool = 1, TypeInt = 2, TypeFloat = 3, TypeString = 4, TypeTexture = 5, TypeTextureCube = 9, TypeSampler = 10,
    TypeSamplerCube = 14, TypePixelShader = 15, TypeVertexShader = 16
};
enum : uint32_t { StateVertexShader = 146, StatePixelShader = 147 };

// Handles: tagged values far above any guest address. Anything else non-zero is a guest string (a name).
enum : reg32
{
    HandleParam = 0xF1000000, HandleTechnique = 0xF2000000, HandlePass = 0xF3000000, HandleAnnotation = 0xF4000000,
    HandleTagMask = 0xFF000000
};

reg32 ld(reg32 a)               { reg32 v; memcpy(&v, g_guestBase + a, 4); return v; }
void st(reg32 a, reg32 v)       { memcpy(g_guestBase + a, &v, 4); }
reg32 arg(const x86::CPU& cpu, unsigned i) { return ld(cpu.esp + 4 + 4 * i); }

std::string guestString(reg32 a, size_t limit = 256)
{
    std::string s;
    while (a && s.size() < limit)
    {
        const char c = char(g_guestBase[a + reg32(s.size())]);
        if (!c)
            break;
        s += c;
    }
    return s;
}

bool sameName(const std::string& a, const std::string& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (toupper(uint8_t(a[i])) != toupper(uint8_t(b[i])))
            return false;
    return true;
}

// A guest copy of a string, made once and kept (descriptions hand these out).
reg32 keptString(const std::string& s, reg32& slot)
{
    if (!slot)
    {
        slot = crt::allocate(reg32(s.size() + 1), true);
        if (slot)
            memcpy(g_guestBase + slot, s.c_str(), s.size() + 1);
    }
    return slot;
}

struct FxType
{
    uint32_t type = 0, cls = 0, rows = 0, cols = 0, elements = 0;
    std::string name, semantic;
    std::vector<FxType> members;

    bool numeric() const    { return cls <= ClassMatrixColumns; }
    bool sampler() const    { return cls == ClassObject && type >= TypeSampler && type <= TypeSamplerCube; }
    bool texture() const    { return cls == ClassObject && type >= TypeTexture && type <= TypeTextureCube; }
    uint32_t count() const  { return elements ? elements : 1; }
    // Bytes of one element.
    uint32_t elementBytes() const
    {
        if (numeric())
            return 4 * rows * cols;
        if (cls == ClassStruct)
        {
            uint32_t n = 0;
            for (const FxType& m : members)
                n += m.bytes();
            return n;
        }
        return 4;
    }
    uint32_t bytes() const  { return elementBytes() * count(); }
};

struct FxState
{
    uint32_t op = 0, index = 0;
    FxType t;
    std::vector<uint8_t> value;
    std::vector<uint8_t> preshader;
    uint32_t object() const
    {
        uint32_t v = 0;
        if (value.size() >= 4)
            memcpy(&v, value.data(), 4);
        return v;
    }
};

// The value of a shared parameter, one per (pool, name), kept for the life of the process: every effect of the pool
// reads and writes it in place. (Before run 96 each set was copied into every other effect of the pool: with ~28
// effects that was ~5% of the game thread, plus the C library time under it.)
struct SharedSlot
{
    std::vector<uint8_t> value;
    Object* texture = nullptr;      // bound: one reference
    uint32_t rev = 1;
};

struct FxParam
{
    FxType t;
    std::vector<uint8_t> value;     // own value; shared parameters use slot->value (v())
    std::vector<FxState> sampler;
    std::vector<uint32_t> annotations;
    Object* texture = nullptr;      // set with SetTexture (bound: one reference); shared: slot->texture (tex())
    bool shared = false;            // one value across the effects of a pool
    bool isWvp = false;             // WorldViewProj: changes every draw, tracked separately from non-WVP gen
    SharedSlot* slot = nullptr;     // shared parameters of an effect in a pool (joinPool)
    reg32 guestName = 0, guestSemantic = 0;
    uint32_t ownRev = 1;
    std::vector<uint8_t>& v()               { return slot ? slot->value : value; }
    const std::vector<uint8_t>& v() const   { return slot ? slot->value : value; }
    Object*& tex()                          { return slot ? slot->texture : texture; }
    Object* tex() const                     { return slot ? slot->texture : texture; }
    uint32_t& rev()                         { return slot ? slot->rev : ownRev; }
    uint32_t rev() const                    { return slot ? slot->rev : ownRev; }
};

enum FxName : uint8_t { FxNameUnknown, FxNameOther, FxNameSky, FxNameWorldReflect, FxNameWorldPrelit };

const float s_zeroFloats[256] = {};

struct FxPass
{
    std::string name;
    std::vector<FxState> states;
    std::vector<uint32_t> annotations;
    reg32 guestName = 0, guestVs = 0, guestPs = 0;
    // Sampler registers of the pass's pixel shader (register, parameter name), read on first use.
    std::vector<std::pair<uint32_t, std::string>> samplers;
    std::vector<int> samplerParams;     // index of each sampler's parameter (-1: none), with samplers
    bool samplersParsed = false;
    // CommitChanges cache (applyPass), built once the samplers are parsed: (stage, texture parameter index) in the
    // order the uncached path sets them; -1 sets no texture (nullptr). Plus the family flags applyFamily needs.
    std::vector<std::pair<uint32_t, int>> commitTextures;
    bool commitCached = false;
    int8_t headlight = -1;              // world family: stage 1 is HEADLIGHT_SAMPLER_OLD (1) or not (0)
    int8_t diffuseStage = -1;           // car family: stage of DIFFUSEMAP_SAMPLER
    int8_t envStage = -2;               // IDI_CAR_FX: stage of ENVIROMAP_SAMPLER (-2: unparsed, -1: none)
    // BeginPass's states in their order, built on first use (applyPass): kind 0 render state (a = state), 1 stage
    // state (b = stage, a = type), 2 sampler state (b = stage, a = type), 3 a state the loop handles itself
    // (a = index in states: sampler texture, pixel shader). Walking the 112-byte FxStates and checking each was
    // ~1.3 % of the game thread (run 428).
    struct Compiled { uint32_t kind, a, b, v; };
    std::vector<Compiled> compiled;
    bool compiledBuilt = false;
};

struct FxTechnique
{
    std::string name;
    int8_t particleKind = -1;           // particle family: 0 particles, 1 flares, 2 streak_flares (skipped)
    std::vector<FxPass> passes;
    std::vector<uint32_t> annotations;
    reg32 guestName = 0;
};

struct FxObject
{
    std::vector<uint8_t> data;      // shader bytecode or a string
    std::string param;              // a parameter this object names instead
    int paramIndex = -2;            // index of param in the effect (-2: not looked up yet)
};

// Bounds-checked reader over the effect body (offsets are relative to the byte after the 8-byte header).
struct Reader
{
    const uint8_t* d;
    size_t n;
    size_t p = 0;
    bool ok = true;

    uint32_t at(size_t off)
    {
        if (off + 4 > n)
        {
            ok = false;
            return 0;
        }
        uint32_t v;
        memcpy(&v, d + off, 4);
        return v;
    }
    uint32_t u32()
    {
        const uint32_t v = at(p);
        p += 4;
        return v;
    }
    std::string str(uint32_t off)
    {
        if (!off)
            return std::string();
        const uint32_t size = at(off);
        if (!ok || off + 4 + size > n)
        {
            ok = false;
            return std::string();
        }
        std::string s(reinterpret_cast<const char*>(d) + off + 4, size);
        return s.substr(0, s.find('\0'));
    }
    std::vector<uint8_t> bytes(size_t off, size_t size)
    {
        if (off + size > n)
        {
            ok = false;
            return std::vector<uint8_t>();
        }
        return std::vector<uint8_t>(d + off, d + off + size);
    }
};

FxType readType(Reader& r, size_t& pos)
{
    FxType t;
    const size_t save = r.p;
    r.p = pos;
    t.type = r.u32();
    t.cls = r.u32();
    t.name = r.str(r.u32());
    t.semantic = r.str(r.u32());
    t.elements = r.u32();
    if (t.cls <= ClassMatrixColumns)
    {
        t.cols = r.u32();
        t.rows = r.u32();
    }
    else if (t.cls == ClassStruct)
    {
        const uint32_t n = r.u32();
        for (uint32_t i = 0; i < n && r.ok && i < 256; ++i)
        {
            size_t member = r.p;
            t.members.push_back(readType(r, member));
            r.p = member;
        }
    }
    pos = r.p;
    r.p = save;
    return t;
}

FxType typeAt(Reader& r, uint32_t off)
{
    size_t pos = off;
    return readType(r, pos);
}

FxState readState(Reader& r);

void readValue(Reader& r, const FxType& t, uint32_t off, std::vector<uint8_t>& value, std::vector<FxState>* sampler)
{
    if (t.sampler() && sampler)
    {
        const size_t save = r.p;
        r.p = off;
        const uint32_t count = r.u32();
        for (uint32_t i = 0; i < count && r.ok && i < 64; ++i)
            sampler->push_back(readState(r));
        r.p = save;
        return;
    }
    value = r.bytes(off, t.bytes());
}

FxState readState(Reader& r)
{
    FxState s;
    s.op = r.u32();
    s.index = r.u32();
    const uint32_t typeOffset = r.u32(), valueOffset = r.u32();
    s.t = typeAt(r, typeOffset);
    readValue(r, s.t, valueOffset, s.value, nullptr);
    return s;
}

}

// Effect families drawn with the port's own programs (Vita preset, as NFSUG2_VITA does it): every technique of the
// family uses one program pair; other effects keep the fixed-function stand-in.
enum FxFamily : uint8_t
{
    FamilyNone,
    FamilyWorld,        // cworld: the "lowlod" world shaders
    FamilyScreen,       // cscreen: clip-space quads, the texture of sampler 0 shown as it is
    FamilyPip,          // cscreen: IDI_RVMPIP_FX's inset (MISCMAP1, the 256x256 scene)
    FamilyCar,          // ccar: harmonic diffuse light, paint and decals, no specular or environment map
    FamilyMask,         // cmask: front-end quads cut out by a mask texture (the minimap)
    FamilyParticle,     // cparticle: camera-facing particle and flare quads (not streak_flares)
    FamilyBone,         // UG1VITA's worldbone_v / world_f: skinned meshes (cutscene characters)
    FamilyUcap          // cucap_v / world_f: the cutscene characters' faces (PCA facial animation, skinned)
};

FxFamily familyOf(const std::string& name)
{
    static pf::LazyBool enabled_setting;
    const bool enabled = enabled_setting.get("carbon_shaders", true);
    if (!enabled)
        return FamilyNone;
    static const char* const world[] = { "IDI_WORLD_FX", "IDI_WORLDNORMALMAP_FX", "IDI_GLASSREFLECTSHADER_FX",
                                         "IDI_WORLDREFLECT_FX", "IDI_WORLDPRELIT_FX", "IDI_SKY_FX" };
    for (const char* w : world)
        if (name == w)
            return FamilyWorld;
    // The scene is drawn into a 640x480 target; visual treatment puts it on the back buffer (run 53's dump).
    if (name == "IDI_VISUALTREATMENT_FX")
        return FamilyScreen;
    // The boss race's picture-in-picture: a 256x256 scene (MISCMAP1) composited into a clip-space quad. The
    // fixed-function stand-in shows stage 0, the 128x128 opacity mask, so the inset had no face.
    if (name == "IDI_RVMPIP_FX")
        return FamilyPip;
    // IDI_CARNORMALMAP_FX (the tyres) has IDI_CAR_FX's inputs; drawn without its normal map. Through the stand-in its
    // model-space positions landed as clip coordinates: a tread-textured block mid-screen (runs 87-91).
    if (name == "IDI_CAR_FX" || name == "IDI_CARNORMALMAP_FX")
        return FamilyCar;
    if (name == "IDI_FE_MASK_FX")
        return FamilyMask;
    if (name == "IDI_PARTICLES_FX" && pf::Config::getBool("carbon_particles", true))
        return FamilyParticle;
    // Skinned meshes: the characters of the cutscenes. Through the stand-in their bone-space positions were drawn
    // without the bones (characters missing).
    if (name == "IDI_WORLDBONE_FX" && pf::Config::getBool("carbon_bones", true))
        return FamilyBone;
    // Their faces: positions rebuilt from PCA weights (through the stand-in: no faces, run 245).
    if (name == "IDI_UCAP_FX" && pf::Config::getBool("carbon_bones", true))
        return FamilyUcap;
    return FamilyNone;
}

class FxEffect : public Object, public EffectPass
{
public:
    FxEffect(Object* device, Object* pool, const std::string& name)
        :   Object(KindFxEffect), m_device(device), m_pool(pool), m_name(name), m_family(familyOf(name))
    {
        if (m_device)
            m_device->addRef();
        s_all.push_back(this);
        ++s_generation;
        if (m_family != FamilyNone)
            m_block = carbonBlockCreate();
    }
    ~FxEffect() override
    {
        leaveDevice();
        if (m_block != NoBlock)
            carbonBlockDestroy(m_block);
        for (FxParam& p : m_params)
            if (p.texture)
                p.texture->unbind();
        ++s_generation;
        for (size_t i = 0; i < s_all.size(); ++i)
            if (s_all[i] == this)
            {
                s_all.erase(s_all.begin() + i);
                break;
            }
        if (m_device)
            m_device->release();
    }

    bool parse(const uint8_t* blob, size_t size);
    void cacheParamIndices();
    void describe() const;
    void joinPool();

    // ---- Handles ----

    struct NameCacheSlot
    {
        reg32    addr = 0;
        uint32_t first4 = 0;
        int16_t  index = -1;
        uint8_t  constRdata = 0;
    };

    inline FxParam* param(reg32 h)
    {
        if (__builtin_expect((h & HandleTagMask) == HandleParam, 1))
            return (h & 0xffffff) < m_params.size() ? &m_params[h & 0xffffff] : nullptr;
        if (__builtin_expect(h != 0 && (h & 0xF0000000) != 0xF0000000 && (h & HandleTagMask) == 0, 1))
        {
            const NameCacheSlot& c = m_nameCache[((h >> 2) ^ (h >> 8)) & 63u];
            if (__builtin_expect(c.addr == h && c.index >= 0, 1))
            {
                if (__builtin_expect(c.constRdata != 0, 1))
                {
                    uint32_t w;
                    memcpy(&w, g_guestBase + h, 4);
                    if (__builtin_expect(w == c.first4, 1))
                        return &m_params[size_t(c.index)];
                }
                else
                {
                    const std::string& pname = m_params[size_t(c.index)].t.name;
                    if (memcmp(pname.c_str(), g_guestBase + h, pname.size() + 1) == 0)
                        return &m_params[size_t(c.index)];
                }
            }
        }
        return paramSlow(h);
    }
    __attribute__((noinline)) FxParam* paramSlow(reg32 h)
    {
        if ((h & HandleTagMask) == HandleAnnotation)
            return (h & 0xffffff) < m_annotations.size() ? &m_annotations[h & 0xffffff] : nullptr;
        if (!h || (h & 0xF0000000) == 0xF0000000)
            return nullptr;
        int found = -1;
        // A name: cached by guest address, checked against the name (the string at h may change).
        for (const std::pair<reg32, int>& c : m_nameIndices)
        {
            const std::string& pname = m_params[size_t(c.second)].t.name;
            if (c.first == h && memcmp(pname.c_str(), g_guestBase + h, pname.size() + 1) == 0)
            {
                found = c.second;
                break;
            }
        }
        if (found < 0)
        {
            found = paramIndex(guestString(h));
            if (found >= 0 && m_nameIndices.size() < 64)
                m_nameIndices.emplace_back(h, found);
        }
        if (found >= 0)
        {
            NameCacheSlot& slot = m_nameCache[((h >> 2) ^ (h >> 8)) & 63u];
            slot.addr = h;
            slot.index = int16_t(found);
            // NFSC.exe .rdata string literals [0x009c1000..0x00a4a000) never mutate; first4 guards against any patch.
            slot.constRdata = (h >= 0x009c1000u && h + 4u <= 0x00a4a000u && m_params[size_t(found)].t.name.size() >= 3) ? 1u : 0u;
            if (slot.constRdata)
                memcpy(&slot.first4, g_guestBase + h, 4);
            return &m_params[size_t(found)];
        }
        return nullptr;
    }
    // paramIndex for string literals (the families' parameter names), cached by pointer.
    int literalIndex(const char* name) const
    {
        for (const std::pair<const char*, int>& c : m_literalIndices)
            if (c.first == name)
                return c.second;
        const int i = paramIndex(std::string(name));
        m_literalIndices.emplace_back(name, i);
        return i;
    }
    int paramIndex(const std::string& name) const
    {
        for (size_t i = 0; i < m_params.size(); ++i)
            if (m_params[i].t.name == name)
                return int(i);
        return -1;
    }
    int technique(reg32 h) const
    {
        if ((h & HandleTagMask) == HandleTechnique)
            return (h & 0xffffff) < m_techniques.size() ? int(h & 0xffffff) : -1;
        if (!h || (h & 0xF0000000) == 0xF0000000)
            return -1;
        const std::string name = guestString(h);
        for (size_t i = 0; i < m_techniques.size(); ++i)
            if (m_techniques[i].name == name)
                return int(i);
        return -1;
    }
    FxPass* pass(reg32 h)
    {
        if ((h & HandleTagMask) != HandlePass)
            return nullptr;
        const uint32_t t = (h >> 12) & 0xfff, p = h & 0xfff;
        return t < m_techniques.size() && p < m_techniques[t].passes.size() ? &m_techniques[t].passes[p] : nullptr;
    }
    // Annotation indices of a parameter, technique or pass handle.
    const std::vector<uint32_t>* annotationsOf(reg32 h)
    {
        if (FxPass* p = pass(h))
            return &p->annotations;
        if ((h & HandleTagMask) == HandleTechnique)
        {
            const int t = technique(h);
            return t >= 0 ? &m_techniques[size_t(t)].annotations : nullptr;
        }
        if (FxParam* p = param(h))
            return &p->annotations;
        const int t = technique(h);
        return t >= 0 ? &m_techniques[size_t(t)].annotations : nullptr;
    }

    // A shared parameter's value reaches the other effects of the pool.
    // (Run 65: the name search over every effect on each set took 7% of the game thread's time.)
    // Shared parameters live in their pool slot (FxParam::slot): nothing to copy.
    // Bump the parameter's revision so applyFamily can skip unchanged carbonBlockStore calls, and track
    // non-WVP float changes so applyFamily can fast-path WVP-only updates in a single comparison.
    void shareParam(FxParam& p)
    {
        uint32_t r = ++p.rev();
        if (__builtin_expect(r == 0, 0))
            p.rev() = 1;
        if (!p.isWvp && !p.t.texture())
        {
            if (p.slot)
            {
                if (++s_sharedNonWvpGen == 0)
                    s_sharedNonWvpGen = 1;
            }
            else
            {
                if (++m_localNonWvpGen == 0)
                    m_localNonWvpGen = 1;
            }
        }
    }
    static void setTexture(FxParam& p, Object* texture)
    {
        Object*& current = p.tex();
        if (current == texture)
            return;
        if (texture)
            texture->bind();
        if (current)
            current->unbind();
        current = texture;
    }

    Object* device() const              { return m_device; }
    Object* pool() const                { return m_pool; }
    const std::string& name() const     { return m_name; }
    FxFamily family() const             { return m_family; }
    uint16_t block() const              { return m_block; }

    // EffectPass: a draw of a family pass. Textures come from the device stages applyPass set.
    void record(EffectDraw& effect, const render::TextureStorage* textures[render::MaxSamplers]) const override
    {
        effect.own = m_block;
        effect.shared = NoBlock;
        effect.kind = m_family == FamilyScreen ? EffectKindCarbonScreen
                    : m_family == FamilyPip ? EffectKindCarbonPip
                    : m_family == FamilyCar ? EffectKindCarbonCar
                    : m_family == FamilyMask ? EffectKindCarbonMask
                    : m_family == FamilyParticle ? EffectKindCarbonParticle
                    : m_family == FamilyBone ? EffectKindCarbonBone
                    : m_family == FamilyUcap ? EffectKindCarbonUcap
                    : m_skyProcedural ? EffectKindCarbonSky : EffectKindCarbonWorld;
        // Car family: the stage the diffuse map is on (s0 in IDI_CAR_FX technique 2, s1 in technique 3).
        // Pip family: pass = the stage of MISCMAP1_SAMPLER (s1 in the ps_2_0 technique, s0 in the ps_1_1 one),
        // pad[0] = the stage of OPACITYMAP_SAMPLER, the mask that gives the inset its alpha.
        effect.pass = m_family == FamilyCar ? m_diffuseStage : m_family == FamilyPip ? 1 : 0;
        effect.pad[0] = m_family == FamilyPip ? 0u : 0xffu;
        if (m_family == FamilyPip && m_technique < m_techniques.size() &&
            m_pass < m_techniques[m_technique].passes.size())
        {
            for (const std::pair<uint32_t, std::string>& sampler : m_techniques[m_technique].passes[m_pass].samplers)
                if (sampler.first < render::MaxSamplers)
                {
                    if (sampler.second == "MISCMAP1_SAMPLER")
                        effect.pass = uint8_t(sampler.first);
                    else if (sampler.second == "OPACITYMAP_SAMPLER")
                        effect.pad[0] = uint8_t(sampler.first);
                }
        }
        else
            effect.pad[0] = (m_family == FamilyCar && m_carReflectActive && m_envStage >= 0) ? uint8_t(m_envStage) : 0xffu;
        effect.pad[1] = 0;
        for (uint32_t i = 0; i < render::MaxSamplers; ++i)
            textures[i] = nullptr;
    }
    const char* effectName() const override { return m_name.c_str(); }
    bool isCarbonScreen() const override { return m_family == FamilyScreen; }
    bool cullCarDraw(uint32_t primitives) const override
    {
        if (m_family != FamilyCar || inFrontend())
            return false;
        static pf::LazyFloat s_carCullDist_setting;
        const float d = s_carCullDist_setting.get("car_cull_dist", 55.0f, 0.0f, 10000.0f);
        static pf::LazyInt s_carMinPrims_setting;
        const uint32_t minPrims = uint32_t(std::max(0, s_carMinPrims_setting.get("car_distant_min_prims", 30)));
        if (d > 0.0f && minPrims > 0 && m_carEyeDistSq > d * d && primitives < minPrims)
            return true;
        // Mid-range non-player cars (22-55 m): skip sub-pixel micro-parts (< 12 prims: bolts/badges/clips)
        // while keeping all body panels, wheels, spoilers, glass, bumpers and lights 100% intact.
        static pf::LazyInt s_carMidMinPrims_setting;
        const uint32_t midMin = uint32_t(std::max(0, s_carMidMinPrims_setting.get("car_mid_min_prims", 12)));
        return midMin > 0 && m_carEyeDistSq > 484.0f && primitives < midMin;
    }
    uint32_t carReflectMinPrims(uint32_t baseMinPrims) const override
    {
        if (m_family != FamilyCar || inFrontend() || m_carEyeDistSq <= 110.25f)
            return baseMinPrims;    // player car (< 10.5 m) and garage showcase: full reflections
        static pf::LazyInt s_otherReflectMinPrims_setting;
        const uint32_t otherMin = uint32_t(std::max(1, s_otherReflectMinPrims_setting.get("car_other_reflect_min_prims", 80)));
        return otherMin > baseMinPrims ? otherMin : baseMinPrims;
    }
    void dump(const void* vertices, uint8_t layout) const override
    {
        float m[16], pos[3] = { 0, 0, 0 }, pb[4] = {};
        floatsOf("WorldViewProj", m, 16);
        floatsOf("cvVertexPowerBrightness", pb, 4);
        if (vertices)
            memcpy(pos, vertices, sizeof(pos));
        float clip[4];
        for (int c = 0; c < 4; ++c)
            clip[c] = pos[0] * m[c] + pos[1] * m[4 + c] + pos[2] * m[8 + c] + m[12 + c];
        const char* tech = m_technique < m_techniques.size() ? m_techniques[m_technique].name.c_str() : "?";
        pf::logInfo("dump:   effect %s technique %u %s, layout %u, vertex 0 (%.2f %.2f %.2f) -> clip (%.2f %.2f %.2f "
                    "%.2f), power/brightness %.2f %.2f", m_name.c_str(), unsigned(m_technique), tech, unsigned(layout),
                    pos[0], pos[1], pos[2], clip[0], clip[1], clip[2], clip[3], pb[0], pb[1]);
        pf::logInfo("dump:   WorldViewProj %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f "
                    "%.3f %.3f", m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12],
                    m[13], m[14], m[15]);
    }
    void leaveDevice()
    {
        if (m_device && m_device->kind() == KindDevice)
        {
            Device* d = static_cast<Device*>(m_device);
            d->setSkipDraws(false);
            d->setSkipOffscreenDraws(false);
            if (d->effectPass() == this)
                d->setEffectPass(nullptr);
        }
    }
    // The effects applyFamily tells apart by name (looked up once).
    FxName nameKind() const
    {
        if (m_nameKind == FxNameUnknown)
            m_nameKind = m_name == "IDI_SKY_FX" ? FxNameSky : m_name == "IDI_WORLDREFLECT_FX" ? FxNameWorldReflect
                       : m_name == "IDI_WORLDPRELIT_FX" ? FxNameWorldPrelit : FxNameOther;
        return m_nameKind;
    }
    // Floats of a numeric parameter (n of them, zero-filled), false when the effect has no such parameter.
    // Zeros when the effect has no such parameter: IDI_WORLDNORMALMAP_FX / WORLDPRELIT_FX / WORLDREFLECT_FX have no
    // cvTextureOffset, and the uninitialized array the world family passed in held stack leftovers of the camera
    // maths, added to every UV: road and building textures slid when the camera view changed (run 259:
    // debug_texoffset, 70 % of the world commits with values like (0.95, -0.027, -0.298, -0.296)).
    bool floatsOf(const char* name, float* out, uint32_t n) const
    {
        const int i = literalIndex(name);
        if (i < 0)
        {
            memset(out, 0, n * 4);
            return false;
        }
        const std::vector<uint8_t>& v = m_params[size_t(i)].v();
        const size_t copied = std::min<size_t>(v.size(), n * 4);
        memcpy(out, v.data(), copied);
        if (copied < n * 4)
            memset(reinterpret_cast<uint8_t*>(out) + copied, 0, n * 4 - copied);
        return true;
    }
    const float* floatsPtr(int16_t idx, uint32_t n, float* scratch) const
    {
        if (idx < 0)
            return s_zeroFloats;
        const std::vector<uint8_t>& v = m_params[size_t(idx)].v();
        const size_t need = size_t(n) * 4;
        if (__builtin_expect(v.size() >= need, 1))
            return reinterpret_cast<const float*>(v.data());
        memset(scratch, 0, need);
        memcpy(scratch, v.data(), v.size());
        return scratch;
    }

    struct ParamIndices
    {
        int16_t wvp = -1;
        int16_t texOffset = -1;
        int16_t powerBrightness = -1;
        int16_t skyFogFalloff = -1;
        int16_t fogColour = -1;
        int16_t localEyePos = -1;
        int16_t timeTicker = -1;
        int16_t worldView = -1;
        int16_t ambientColour = -1;
        int16_t blendMatrices = -1;
        int16_t pcaX = -1;
        int16_t pcaY = -1;
        int16_t pcaZ = -1;
        int16_t harmonic = -1;
        int16_t diffuseMin = -1;
        int16_t diffuseRange = -1;
        int16_t powers = -1;
        int16_t clampAndScales = -1;
        int16_t vinylScales = -1;
        int16_t flakes = -1;
        int16_t envmapMin = -1;
        int16_t envmapRange = -1;
        int16_t headlightWvp = -1;
        int16_t headlightScale = -1;
    } m_idx;

    std::vector<FxParam>        m_params;
    std::vector<FxParam>        m_annotations;
    std::vector<FxTechnique>    m_techniques;
    std::map<uint32_t, FxObject> m_objects;
    uint32_t                    m_technique = 0;
    uint32_t                    m_pass = 0xffffffff;
    bool                        m_begun = false;
    reg32                       m_guestCreator = 0;
    uint32_t paramRev(int16_t idx) const
    {
        return idx >= 0 ? m_params[size_t(idx)].rev() : 1u;
    }

    uint32_t                    m_slotRev[CarbonSlotCount] = {};
    uint32_t                    m_lastEnvRev[3] = {};
    uint32_t                    m_localNonWvpGen = 1;
    uint32_t                    m_lastLocalGen = 0;
    uint32_t                    m_lastSharedGen = 0;
    uint32_t                    m_lastAppliedTech = 0xffffffffu;
    uint32_t                    m_lastAppliedPass = 0xffffffffu;
    bool                        m_fastValid = false;
    uint8_t                     m_lastMode = 0xffu;
    int8_t                      m_lastHeadlightProjects = -1;
    bool                        m_carEnvNonZero = false;
    bool                        m_carEnvValid = false;
    bool                        m_skyProcedural = false;
    bool                        m_isScreenEffect = false;
    bool                        m_carReflectActive = false;
    float                       m_carEyeDistSq = 0.0f;
    mutable FxName m_nameKind = FxNameUnknown;
    NameCacheSlot               m_nameCache[64];
    std::vector<std::pair<reg32, int>> m_nameIndices;       // param() cache for name handles
    mutable std::vector<std::pair<const char*, int>> m_literalIndices;     // literalIndex cache   // IDI_SKY_FX technique 0 open: csky programs
    uint8_t                     m_diffuseStage = 1;     // car family: stage of DIFFUSEMAP_SAMPLER in the open pass
    int8_t                      m_envStage = -1;        // IDI_CAR_FX: stage of ENVIROMAP_SAMPLER in the open pass
    static uint32_t             s_sharedNonWvpGen;

private:
    Object*                     m_device;
    Object*                     m_pool;
    std::string                 m_name;
    FxFamily                    m_family;
    uint16_t                    m_block = NoBlock;
    static std::vector<FxEffect*> s_all;
    static uint32_t s_generation;       // changes when an effect is created or destroyed
};

std::vector<FxEffect*> FxEffect::s_all;
uint32_t FxEffect::s_generation = 0;
uint32_t FxEffect::s_sharedNonWvpGen = 1;

namespace
{

void readAnnotations(Reader& r, uint32_t count, FxEffect& fx, std::vector<uint32_t>& out)
{
    for (uint32_t i = 0; i < count && r.ok && i < 256; ++i)
    {
        const uint32_t typeOffset = r.u32(), valueOffset = r.u32();
        FxParam a;
        a.t = typeAt(r, typeOffset);
        readValue(r, a.t, valueOffset, a.value, nullptr);
        out.push_back(uint32_t(fx.m_annotations.size()));
        fx.m_annotations.push_back(std::move(a));
    }
}

}

bool FxEffect::parse(const uint8_t* blob, size_t size)
{
    if (size < 8)
        return false;
    uint32_t tag, start;
    memcpy(&tag, blob, 4);
    memcpy(&start, blob + 4, 4);
    if (tag != 0xFEFF0901)
        return false;
    Reader r{ blob + 8, size - 8 };
    r.p = start;
    const uint32_t paramCount = r.u32(), techniqueCount = r.u32();
    r.u32();
    r.u32();
    for (uint32_t i = 0; i < paramCount && r.ok && i < 4096; ++i)
    {
        FxParam p;
        const uint32_t typeOffset = r.u32(), valueOffset = r.u32();
        p.shared = (r.u32() & 1) != 0;
        readAnnotations(r, r.u32(), *this, p.annotations);
        p.t = typeAt(r, typeOffset);
        readValue(r, p.t, valueOffset, p.value, &p.sampler);
        if (p.value.size() < p.t.bytes() && p.t.cls != ClassObject)
            p.value.resize(p.t.bytes(), 0);
        m_params.push_back(std::move(p));
    }
    for (uint32_t i = 0; i < techniqueCount && r.ok && i < 256; ++i)
    {
        FxTechnique t;
        t.name = r.str(r.u32());
        const uint32_t annotations = r.u32(), passes = r.u32();
        readAnnotations(r, annotations, *this, t.annotations);
        for (uint32_t j = 0; j < passes && r.ok && j < 256; ++j)
        {
            FxPass p;
            p.name = r.str(r.u32());
            const uint32_t passAnnotations = r.u32(), states = r.u32();
            readAnnotations(r, passAnnotations, *this, p.annotations);
            for (uint32_t k = 0; k < states && r.ok && k < 1024; ++k)
                p.states.push_back(readState(r));
            t.passes.push_back(std::move(p));
        }
        m_techniques.push_back(std::move(t));
    }
    const uint32_t strings = r.u32(), resources = r.u32();
    for (uint32_t i = 0; i < strings && r.ok && i < 65536; ++i)
    {
        const uint32_t id = r.u32(), length = r.u32();
        m_objects[id].data = r.bytes(r.p, length);
        r.p += (length + 3) & ~3u;
    }
    for (uint32_t i = 0; i < resources && r.ok && i < 65536; ++i)
    {
        const uint32_t tech = r.u32(), index = r.u32();
        r.u32();                                            // element
        const uint32_t state = r.u32(), usage = r.u32(), length = r.u32();
        std::vector<uint8_t> data = r.bytes(r.p, length);
        r.p += (length + 3) & ~3u;
        FxState* s = nullptr;
        if (tech == 0xffffffff)
        {
            if (index < m_params.size() && state < m_params[index].sampler.size())
                s = &m_params[index].sampler[state];
        }
        else if (tech < m_techniques.size() && index < m_techniques[tech].passes.size()
                 && state < m_techniques[tech].passes[index].states.size())
        {
            s = &m_techniques[tech].passes[index].states[state];
        }
        if (!s)
            continue;
        if (s->t.cls != ClassObject)
        {
            if (usage == 0)
                s->preshader = std::move(data);     // a value computed from parameters
            continue;
        }
        FxObject& o = m_objects[s->object()];
        if (usage == 0)
            o.data = std::move(data);
        else if (usage == 1)
            o.param = std::string(reinterpret_cast<const char*>(data.data()), data.size()).c_str();
    }
    if (r.ok)
        cacheParamIndices();
    return r.ok;
}

void FxEffect::cacheParamIndices()
{
    m_nameKind = m_name == "IDI_SKY_FX" ? FxNameSky : m_name == "IDI_WORLDREFLECT_FX" ? FxNameWorldReflect
               : m_name == "IDI_WORLDPRELIT_FX" ? FxNameWorldPrelit : FxNameOther;
    m_isScreenEffect = (m_name == "IDI_SCREENEFFECT_FX");
    m_idx.wvp = int16_t(paramIndex("WorldViewProj"));
    m_idx.texOffset = int16_t(paramIndex("cvTextureOffset"));
    m_idx.powerBrightness = int16_t(paramIndex("cvVertexPowerBrightness"));
    m_idx.skyFogFalloff = int16_t(paramIndex("cfSkyFogFalloff"));
    m_idx.fogColour = int16_t(paramIndex("cvFogColour"));
    m_idx.localEyePos = int16_t(paramIndex("cvLocalEyePos"));
    m_idx.timeTicker = int16_t(paramIndex("cfTimeTicker"));
    m_idx.worldView = int16_t(paramIndex("cmWorldView"));
    m_idx.ambientColour = int16_t(paramIndex("ambient_colour"));
    m_idx.blendMatrices = int16_t(paramIndex("camBlendMatrices"));
    m_idx.pcaX = int16_t(paramIndex("cavPcaWeightsX"));
    m_idx.pcaY = int16_t(paramIndex("cavPcaWeightsY"));
    m_idx.pcaZ = int16_t(paramIndex("cavPcaWeightsZ"));
    m_idx.harmonic = int16_t(paramIndex("cavHarmonicCoeff"));
    m_idx.diffuseMin = int16_t(paramIndex("cvDiffuseMin"));
    m_idx.diffuseRange = int16_t(paramIndex("cvDiffuseRange"));
    m_idx.powers = int16_t(paramIndex("cvPowers"));
    m_idx.clampAndScales = int16_t(paramIndex("cvClampAndScales"));
    m_idx.vinylScales = int16_t(paramIndex("cvVinylScales"));
    m_idx.flakes = int16_t(paramIndex("cvFlakes"));
    m_idx.envmapMin = int16_t(paramIndex("cvEnvmapMin"));
    m_idx.envmapRange = int16_t(paramIndex("cvEnvmapRange"));
    m_idx.headlightWvp = int16_t(paramIndex("cmHeadlight1WVP"));
    m_idx.headlightScale = int16_t(paramIndex("headlight_colour_scale"));
    if (m_idx.wvp >= 0)
        m_params[size_t(m_idx.wvp)].isWvp = true;
}

void FxEffect::describe() const
{
    size_t passes = 0, shaders = 0;
    for (const FxTechnique& t : m_techniques)
        for (const FxPass& p : t.passes)
        {
            ++passes;
            for (const FxState& s : p.states)
                if ((s.op == StateVertexShader || s.op == StatePixelShader) && s.t.cls == ClassObject)
                {
                    const auto it = m_objects.find(s.object());
                    shaders += it != m_objects.end() && it->second.data.size() >= 4;
                }
        }
    pf::logInfo("d3dx9: effect %s: %u parameters, %u techniques, %u passes, %u shaders", m_name.c_str(),
                unsigned(m_params.size()), unsigned(m_techniques.size()), unsigned(passes), unsigned(shaders));
}

void FxEffect::joinPool()
{
    if (!m_pool)
        return;
    static std::map<std::pair<Object*, std::string>, SharedSlot*> s_slots;
    for (FxParam& p : m_params)
    {
        if (!p.shared)
            continue;
        SharedSlot*& slot = s_slots[std::make_pair(m_pool, p.t.name)];
        if (!slot)
        {
            // The first effect of the pool with the parameter gives its default value.
            slot = new SharedSlot();
            slot->value = p.value;
        }
        if (slot->value.size() != p.value.size())
            continue;       // same name, other type: keeps its own value
        p.slot = slot;
    }
}

// ---- Methods -------------------------------------------------------------------------------------------------------

namespace
{

FxEffect* self(const x86::CPU& cpu)
{
    Object* o = lookup(arg(cpu, 0));
    return o && o->kind() == KindFxEffect ? static_cast<FxEffect*>(o) : nullptr;
}

void logOnce(const char* method)
{
    static std::vector<std::string> seen;
    for (const std::string& s : seen)
        if (s == method)
            return;
    seen.push_back(method);
    pf::logError("d3dx9: ID3DXEffect::%s is not implemented (answers E_NOTIMPL)", method);
}

typedef reg32 (*FxMethod)(FxEffect& fx, const x86::CPU& cpu);

struct FxEntry
{
    const char* name;
    uint32_t    args;       // stack arguments including this
    FxMethod    method;     // null: E_NOTIMPL (logged once)
};

// ---- Descriptions and handles ----

reg32 GetDesc(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 out = arg(cpu, 1);
    if (!out)
        return D3DERR_INVALIDCALL;
    st(out + 0, keptString("NFSCVita fx_2_0", fx.m_guestCreator));
    st(out + 4, reg32(fx.m_params.size()));
    st(out + 8, reg32(fx.m_techniques.size()));
    st(out + 12, 0);
    return D3D_OK;
}

void writeParamDesc(FxParam& p, reg32 out)
{
    st(out + 0, keptString(p.t.name, p.guestName));
    st(out + 4, p.t.semantic.empty() ? 0 : keptString(p.t.semantic, p.guestSemantic));
    st(out + 8, p.t.cls);
    st(out + 12, p.t.type);
    st(out + 16, p.t.rows);
    st(out + 20, p.t.cols);
    st(out + 24, p.t.elements);
    st(out + 28, reg32(p.annotations.size()));
    st(out + 32, reg32(p.t.members.size()));
    st(out + 36, p.shared ? 1 : 0);
    st(out + 40, p.t.bytes());
}

reg32 GetParameterDesc(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 out = arg(cpu, 2);
    if (!p || !out)
        return D3DERR_INVALIDCALL;
    writeParamDesc(*p, out);
    return D3D_OK;
}

reg32 GetTechniqueDesc(FxEffect& fx, const x86::CPU& cpu)
{
    const int t = fx.technique(arg(cpu, 1));
    const reg32 out = arg(cpu, 2);
    if (t < 0 || !out)
        return D3DERR_INVALIDCALL;
    FxTechnique& tech = fx.m_techniques[size_t(t)];
    st(out + 0, keptString(tech.name, tech.guestName));
    st(out + 4, reg32(tech.passes.size()));
    st(out + 8, reg32(tech.annotations.size()));
    return D3D_OK;
}

reg32 GetPassDesc(FxEffect& fx, const x86::CPU& cpu)
{
    FxPass* p = fx.pass(arg(cpu, 1));
    const reg32 out = arg(cpu, 2);
    if (!p || !out)
        return D3DERR_INVALIDCALL;
    st(out + 0, keptString(p->name, p->guestName));
    st(out + 4, reg32(p->annotations.size()));
    // Shader functions: guest copies of the bytecode.
    for (int which = 0; which < 2; ++which)
    {
        reg32& slot = which ? p->guestPs : p->guestVs;
        if (!slot)
            for (const FxState& s : p->states)
                if (s.op == (which ? StatePixelShader : StateVertexShader) && s.t.cls == ClassObject)
                {
                    const auto it = fx.m_objects.find(s.object());
                    if (it != fx.m_objects.end() && it->second.data.size() >= 4)
                    {
                        slot = crt::allocate(reg32(it->second.data.size()));
                        if (slot)
                            memcpy(g_guestBase + slot, it->second.data.data(), it->second.data.size());
                    }
                }
        st(out + 8 + 4 * which, slot);
    }
    return D3D_OK;
}

reg32 GetParameter(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 parent = arg(cpu, 1), index = arg(cpu, 2);
    if (parent)
        return 0;                       // struct members: not used by Carbon so far
    return index < fx.m_params.size() ? HandleParam | index : 0;
}

reg32 GetParameterByName(FxEffect& fx, const x86::CPU& cpu)
{
    if (arg(cpu, 1))
        return 0;
    const int i = fx.paramIndex(guestString(arg(cpu, 2)));
    return i >= 0 ? HandleParam | reg32(i) : 0;
}

reg32 GetParameterBySemantic(FxEffect& fx, const x86::CPU& cpu)
{
    if (arg(cpu, 1))
        return 0;
    const std::string semantic = guestString(arg(cpu, 2));
    for (size_t i = 0; i < fx.m_params.size(); ++i)
        if (sameName(fx.m_params[i].t.semantic, semantic))
            return HandleParam | reg32(i);
    return 0;
}

reg32 GetTechnique(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 index = arg(cpu, 1);
    return index < fx.m_techniques.size() ? HandleTechnique | index : 0;
}

reg32 GetTechniqueByName(FxEffect& fx, const x86::CPU& cpu)
{
    const std::string name = guestString(arg(cpu, 1));
    for (size_t i = 0; i < fx.m_techniques.size(); ++i)
        if (fx.m_techniques[i].name == name)
            return HandleTechnique | reg32(i);
    return 0;
}

reg32 GetPass(FxEffect& fx, const x86::CPU& cpu)
{
    const int t = fx.technique(arg(cpu, 1));
    const reg32 index = arg(cpu, 2);
    if (t < 0 || index >= fx.m_techniques[size_t(t)].passes.size())
        return 0;
    return HandlePass | (reg32(t) << 12) | index;
}

reg32 GetPassByName(FxEffect& fx, const x86::CPU& cpu)
{
    const int t = fx.technique(arg(cpu, 1));
    if (t < 0)
        return 0;
    const std::string name = guestString(arg(cpu, 2));
    const std::vector<FxPass>& passes = fx.m_techniques[size_t(t)].passes;
    for (size_t i = 0; i < passes.size(); ++i)
        if (passes[i].name == name)
            return HandlePass | (reg32(t) << 12) | reg32(i);
    return 0;
}

reg32 GetFunction(FxEffect&, const x86::CPU&)
{
    return 0;
}

reg32 GetAnnotation(FxEffect& fx, const x86::CPU& cpu)
{
    const std::vector<uint32_t>* list = fx.annotationsOf(arg(cpu, 1));
    const reg32 index = arg(cpu, 2);
    return list && index < list->size() ? HandleAnnotation | (*list)[index] : 0;
}

reg32 GetAnnotationByName(FxEffect& fx, const x86::CPU& cpu)
{
    const std::vector<uint32_t>* list = fx.annotationsOf(arg(cpu, 1));
    if (!list)
        return 0;
    const std::string name = guestString(arg(cpu, 2));
    for (uint32_t a : *list)
        if (fx.m_annotations[a].t.name == name)
            return HandleAnnotation | a;
    return 0;
}

// ---- Values ----
// Numeric values are kept as the effect file stores them: 4 bytes per component, bool/int as integers, floats as
// floats. Matrices are kept row-major whatever their class (the renderer transposes for column-major constants).

uint32_t components(const FxParam& p)
{
    return p.t.numeric() ? uint32_t(p.v().size() / 4) : 0;
}

void putFloat(FxParam& p, uint32_t i, float f)
{
    if (i >= components(p))
        return;
    if (p.t.type == TypeFloat)
        memcpy(&p.v()[4 * i], &f, 4);
    else
    {
        const int32_t v = p.t.type == TypeBool ? (f != 0.0f) : int32_t(f);
        memcpy(&p.v()[4 * i], &v, 4);
    }
}

void putInt(FxParam& p, uint32_t i, int32_t n)
{
    if (i >= components(p))
        return;
    if (p.t.type == TypeFloat)
    {
        const float f = float(n);
        memcpy(&p.v()[4 * i], &f, 4);
    }
    else
    {
        const int32_t v = p.t.type == TypeBool ? (n != 0) : n;
        memcpy(&p.v()[4 * i], &v, 4);
    }
}

float getFloat(const FxParam& p, uint32_t i)
{
    if (i >= components(p))
        return 0.0f;
    if (p.t.type == TypeFloat)
    {
        float f;
        memcpy(&f, &p.v()[4 * i], 4);
        return f;
    }
    int32_t v;
    memcpy(&v, &p.v()[4 * i], 4);
    return float(v);
}

int32_t getInt(const FxParam& p, uint32_t i)
{
    if (i >= components(p))
        return 0;
    if (p.t.type == TypeFloat)
    {
        float f;
        memcpy(&f, &p.v()[4 * i], 4);
        return int32_t(f);
    }
    int32_t v;
    memcpy(&v, &p.v()[4 * i], 4);
    return v;
}

float asFloat(reg32 bits)
{
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

reg32 SetValue(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), bytes = arg(cpu, 3);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    if (p->t.texture())
    {
        FxEffect::setTexture(*p, lookup(ld(data)));
        fx.shareParam(*p);
        return D3D_OK;
    }
    const size_t n = std::min<size_t>(bytes, p->v().size());
    memcpy(p->v().data(), g_guestBase + data, n);
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetValue(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), bytes = arg(cpu, 3);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    if (p->t.texture())
    {
        if (p->tex())
            p->tex()->addRef();
        st(data, p->tex() ? p->tex()->guest() : 0);
        return D3D_OK;
    }
    memcpy(g_guestBase + data, p->v().data(), std::min<size_t>(bytes, p->v().size()));
    return D3D_OK;
}

reg32 SetBool(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p)
        return D3DERR_INVALIDCALL;
    putInt(*p, 0, arg(cpu, 2) != 0);
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetBool(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p || !arg(cpu, 2))
        return D3DERR_INVALIDCALL;
    st(arg(cpu, 2), getInt(*p, 0) != 0);
    return D3D_OK;
}

reg32 SetInt(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p)
        return D3DERR_INVALIDCALL;
    putInt(*p, 0, int32_t(arg(cpu, 2)));
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetInt(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p || !arg(cpu, 2))
        return D3DERR_INVALIDCALL;
    st(arg(cpu, 2), reg32(getInt(*p, 0)));
    return D3D_OK;
}

reg32 SetFloat(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p)
        return D3DERR_INVALIDCALL;
    const reg32 bits = arg(cpu, 2);
    std::vector<uint8_t>& v = p->v();
    if (__builtin_expect(p->t.type == TypeFloat && v.size() >= 4, 1))
        memcpy(v.data(), &bits, 4);
    else
        putFloat(*p, 0, asFloat(bits));
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetFloat(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p || !arg(cpu, 2))
        return D3DERR_INVALIDCALL;
    const float f = getFloat(*p, 0);
    memcpy(g_guestBase + arg(cpu, 2), &f, 4);
    return D3D_OK;
}

// Arrays of `count` items of `width` components from guest memory (ints or floats).
reg32 setArray(FxEffect& fx, const x86::CPU& cpu, uint32_t width, bool ints, bool boolean)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), count = arg(cpu, 3);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    for (uint32_t i = 0; i < count * width; ++i)
    {
        const reg32 v = ld(data + 4 * i);
        if (ints)
            putInt(*p, i, boolean ? (v != 0) : int32_t(v));
        else
            putFloat(*p, i, asFloat(v));
    }
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 getArray(FxEffect& fx, const x86::CPU& cpu, uint32_t width, bool ints)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), count = arg(cpu, 3);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    for (uint32_t i = 0; i < count * width; ++i)
    {
        if (ints)
            st(data + 4 * i, reg32(getInt(*p, i)));
        else
        {
            const float f = getFloat(*p, i);
            memcpy(g_guestBase + data + 4 * i, &f, 4);
        }
    }
    return D3D_OK;
}

reg32 SetBoolArray(FxEffect& fx, const x86::CPU& cpu)   { return setArray(fx, cpu, 1, true, true); }
reg32 GetBoolArray(FxEffect& fx, const x86::CPU& cpu)   { return getArray(fx, cpu, 1, true); }
reg32 SetIntArray(FxEffect& fx, const x86::CPU& cpu)    { return setArray(fx, cpu, 1, true, false); }
reg32 GetIntArray(FxEffect& fx, const x86::CPU& cpu)    { return getArray(fx, cpu, 1, true); }
reg32 SetFloatArray(FxEffect& fx, const x86::CPU& cpu)  { return setArray(fx, cpu, 1, false, false); }
reg32 GetFloatArray(FxEffect& fx, const x86::CPU& cpu)  { return getArray(fx, cpu, 1, false); }

// A vector parameter takes as many components as it has (up to 4).
reg32 SetVector(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    std::vector<uint8_t>& v = p->v();
    if (__builtin_expect(p->t.type == TypeFloat, 1))
    {
        const size_t n = v.size() < 16 ? v.size() : 16;
        if (n)
        {
            if (memcmp(v.data(), g_guestBase + data, n) == 0)
                return D3D_OK;
            memcpy(v.data(), g_guestBase + data, n);
        }
    }
    else
    {
        for (uint32_t i = 0; i < 4; ++i)
            putFloat(*p, i, asFloat(ld(data + 4 * i)));
    }
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetVector(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    for (uint32_t i = 0; i < 4; ++i)
    {
        const float f = getFloat(*p, i);
        memcpy(g_guestBase + data + 4 * i, &f, 4);
    }
    return D3D_OK;
}

reg32 SetVectorArray(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p)
        return D3DERR_INVALIDCALL;
    // Vectors of an array are as wide as the parameter's columns.
    const uint32_t width = p->t.cols ? p->t.cols : 4;
    const reg32 data = arg(cpu, 2), count = arg(cpu, 3);
    if (!data)
        return D3DERR_INVALIDCALL;
    std::vector<uint8_t>& dst = p->v();
    if (__builtin_expect(p->t.type == TypeFloat && width == 4, 1))
    {
        const size_t n = std::min<size_t>(size_t(count) * 16, dst.size());
        if (n)
        {
            if (memcmp(dst.data(), g_guestBase + data, n) == 0)
                return D3D_OK;
            memcpy(dst.data(), g_guestBase + data, n);
        }
    }
    else
    {
        for (uint32_t v = 0; v < count; ++v)
            for (uint32_t c = 0; c < width; ++c)
                putFloat(*p, v * width + c, asFloat(ld(data + 16 * v + 4 * c)));
    }
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetVectorArray(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), count = arg(cpu, 3);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    const uint32_t width = p->t.cols ? p->t.cols : 4;
    for (uint32_t v = 0; v < count; ++v)
        for (uint32_t c = 0; c < 4; ++c)
        {
            const float f = c < width ? getFloat(*p, v * width + c) : 0.0f;
            memcpy(g_guestBase + data + 16 * v + 4 * c, &f, 4);
        }
    return D3D_OK;
}

// Matrix `m` (16 guest floats, row-major) into matrix element `element` of the parameter.
void putMatrix(FxParam& p, uint32_t element, reg32 m, bool transpose)
{
    const uint32_t rows = p.t.rows ? p.t.rows : 4, cols = p.t.cols ? p.t.cols : 4;
    const uint32_t base = element * rows * cols;
    // float4x4: straight copy (run 151: setMatrices took 2.2 % of the game thread through putFloat).
    std::vector<uint8_t>& v = p.v();
    if (p.t.type == TypeFloat && rows == 4 && cols == 4 && 4 * size_t(base) + 64 <= v.size())
    {
        float* to = reinterpret_cast<float*>(&v[4 * size_t(base)]);
        if (!transpose)
            memcpy(to, g_guestBase + m, 64);
        else
        {
            float in[16];
            memcpy(in, g_guestBase + m, 64);
            for (uint32_t r = 0; r < 4; ++r)
                for (uint32_t c = 0; c < 4; ++c)
                    to[r * 4 + c] = in[c * 4 + r];
        }
        return;
    }
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
        {
            const reg32 source = transpose ? m + 4 * (c * 4 + r) : m + 4 * (r * 4 + c);
            putFloat(p, base + r * cols + c, asFloat(ld(source)));
        }
}

void getMatrix(const FxParam& p, uint32_t element, reg32 m, bool transpose)
{
    const uint32_t rows = p.t.rows ? p.t.rows : 4, cols = p.t.cols ? p.t.cols : 4;
    const uint32_t base = element * rows * cols;
    for (uint32_t r = 0; r < 4; ++r)
        for (uint32_t c = 0; c < 4; ++c)
        {
            const float f = r < rows && c < cols ? getFloat(p, base + r * cols + c) : (r == c ? 1.0f : 0.0f);
            const reg32 target = transpose ? m + 4 * (c * 4 + r) : m + 4 * (r * 4 + c);
            memcpy(g_guestBase + target, &f, 4);
        }
}

reg32 setMatrices(FxEffect& fx, const x86::CPU& cpu, bool array, bool pointers, bool transpose)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), count = array ? arg(cpu, 3) : 1;
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    if (__builtin_expect(!array && !pointers && !transpose && p->t.type == TypeFloat
                         && (p->t.rows == 4 || p->t.rows == 0) && (p->t.cols == 4 || p->t.cols == 0), 1))
    {
        std::vector<uint8_t>& v = p->v();
        if (__builtin_expect(v.size() >= 64, 1))
        {
            if (memcmp(v.data(), g_guestBase + data, 64) == 0)
                return D3D_OK;
            memcpy(v.data(), g_guestBase + data, 64);
            fx.shareParam(*p);
            return D3D_OK;
        }
    }
    for (uint32_t i = 0; i < count; ++i)
        putMatrix(*p, i, pointers ? ld(data + 4 * i) : data + 64 * i, transpose);
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 getMatrices(FxEffect& fx, const x86::CPU& cpu, bool array, bool pointers, bool transpose)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), count = array ? arg(cpu, 3) : 1;
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    for (uint32_t i = 0; i < count; ++i)
        getMatrix(*p, i, pointers ? ld(data + 4 * i) : data + 64 * i, transpose);
    return D3D_OK;
}

reg32 SetMatrix(FxEffect& fx, const x86::CPU& cpu)                 { return setMatrices(fx, cpu, false, false, false); }
reg32 GetMatrix(FxEffect& fx, const x86::CPU& cpu)                 { return getMatrices(fx, cpu, false, false, false); }
reg32 SetMatrixArray(FxEffect& fx, const x86::CPU& cpu)            { return setMatrices(fx, cpu, true, false, false); }
reg32 GetMatrixArray(FxEffect& fx, const x86::CPU& cpu)            { return getMatrices(fx, cpu, true, false, false); }
reg32 SetMatrixPointerArray(FxEffect& fx, const x86::CPU& cpu)     { return setMatrices(fx, cpu, true, true, false); }
reg32 GetMatrixPointerArray(FxEffect& fx, const x86::CPU& cpu)     { return getMatrices(fx, cpu, true, true, false); }
reg32 SetMatrixTranspose(FxEffect& fx, const x86::CPU& cpu)        { return setMatrices(fx, cpu, false, false, true); }
reg32 GetMatrixTranspose(FxEffect& fx, const x86::CPU& cpu)        { return getMatrices(fx, cpu, false, false, true); }
reg32 SetMatrixTransposeArray(FxEffect& fx, const x86::CPU& cpu)   { return setMatrices(fx, cpu, true, false, true); }
reg32 GetMatrixTransposeArray(FxEffect& fx, const x86::CPU& cpu)   { return getMatrices(fx, cpu, true, false, true); }
reg32 SetMatrixTransposePointerArray(FxEffect& fx, const x86::CPU& cpu) { return setMatrices(fx, cpu, true, true, true); }
reg32 GetMatrixTransposePointerArray(FxEffect& fx, const x86::CPU& cpu) { return getMatrices(fx, cpu, true, true, true); }

reg32 SetTexture(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p)
        return D3DERR_INVALIDCALL;
    const reg32 texture = arg(cpu, 2);
    Object* o = texture ? lookup(texture) : nullptr;
    if (texture && !o)
        return D3DERR_INVALIDCALL;
    FxEffect::setTexture(*p, o);
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetTexture(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 out = arg(cpu, 2);
    if (!p || !out)
        return D3DERR_INVALIDCALL;
    if (p->tex())
        p->tex()->addRef();
    st(out, p->tex() ? p->tex()->guest() : 0);
    return D3D_OK;
}

reg32 GetShader(FxEffect&, const x86::CPU& cpu)
{
    if (arg(cpu, 2))
        st(arg(cpu, 2), 0);             // no IDirect3D*Shader9 objects in the port
    return D3D_OK;
}

reg32 SetArrayRange(FxEffect&, const x86::CPU&)
{
    return D3D_OK;
}

// ---- Techniques and passes ----

reg32 GetPool(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 out = arg(cpu, 1);
    if (!out)
        return D3DERR_INVALIDCALL;
    if (fx.pool())
        fx.pool()->addRef();
    st(out, fx.pool() ? fx.pool()->guest() : 0);
    return D3D_OK;
}

reg32 SetTechnique(FxEffect& fx, const x86::CPU& cpu)
{
    const int t = fx.technique(arg(cpu, 1));
    if (t < 0)
        return D3DERR_INVALIDCALL;
    fx.m_technique = uint32_t(t);
    // UCAP faces: technique 0 builds the colour from a PCA texture atlas (five tiles of DIFFUSEMAP and per-frame
    // colour weights), which cucap_v / world_f would show as a rainbow atlas (run 247); technique 2 ("main_1_1", the
    // PC's lowest) binds the plain face texture (HEIGHTMAP) to stage 0 and draws it: the pass states of that
    // technique are applied instead. Setting ucap_technique (default 2; -1 keeps the game's choice).
    static pf::LazyInt ucap_setting;
    const int ucap = ucap_setting.get("ucap_technique", 2);
    if (fx.family() == FamilyUcap && ucap >= 0 && uint32_t(ucap) < fx.m_techniques.size())
        fx.m_technique = uint32_t(ucap);
    return D3D_OK;
}

reg32 GetCurrentTechnique(FxEffect& fx, const x86::CPU&)
{
    return HandleTechnique | fx.m_technique;
}

reg32 ValidateTechnique(FxEffect& fx, const x86::CPU& cpu)
{
    return fx.technique(arg(cpu, 1)) >= 0 ? D3D_OK : D3DERR_INVALIDCALL;
}

// Every technique counts as valid; the next one after the handle (0: from the first).
reg32 FindNextValidTechnique(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 out = arg(cpu, 2);
    if (!out)
        return D3DERR_INVALIDCALL;
    const int t = arg(cpu, 1) ? fx.technique(arg(cpu, 1)) : -1;
    const uint32_t next = uint32_t(t + 1);
    st(out, next < fx.m_techniques.size() ? HandleTechnique | next : 0);
    return next < fx.m_techniques.size() ? D3D_OK : 1;     // S_FALSE
}

reg32 IsParameterUsed(FxEffect&, const x86::CPU&)
{
    return 1;
}

reg32 Begin(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 out = arg(cpu, 1);
    const uint32_t passes = fx.m_technique < fx.m_techniques.size()
                          ? uint32_t(fx.m_techniques[fx.m_technique].passes.size()) : 0;
    if (out)
        st(out, passes);
    fx.m_begun = true;
    fx.m_pass = 0xffffffff;
    return D3D_OK;
}

// ---- Pass states on the device ----
// Until the shaders are translated, a pass's draws use the fixed-function path; the pass still sets what that path
// can use: its render and texture stage states, and the textures (and sampler states) of the samplers its pixel
// shader reads. State positions are those of Wine's d3dx9 effect.c state table (as the Mac port's kit uses them).

// Positions 0..102: the D3DRENDERSTATETYPE at each.
const uint8_t FxRenderState[103] = {
    7,   8,   9,   14,  15,  16,  19,  20,  22,  23,  24,  25,  26,  27,  28,  29,
    34,  35,  36,  37,  38,  48,  52,  53,  54,  55,  56,  57,  58,  59,  60,  128,
    129, 130, 131, 132, 133, 134, 135, 198, 199, 200, 201, 202, 203, 204, 205, 136,
    137, 139, 140, 141, 142, 143, 145, 146, 147, 148, 151, 152, 154, 155, 166, 156,
    157, 158, 159, 160, 161, 162, 163, 165, 167, 168, 170, 171, 172, 173, 174, 175,
    176, 178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 192,
    193, 194, 195, 206, 207, 208, 209,
};
// Positions 103..120: the D3DTEXTURESTAGESTATETYPE of each.
const uint8_t FxStageState[18] = { 1, 26, 2, 3, 4, 27, 5, 6, 28, 7, 8, 9, 10, 11, 22, 23, 24, 32 };
const uint32_t FxOpPixelShader = 147;
const uint32_t FxOpSamplerTexture = 164;
const uint32_t FxOpSamplerFirst = 165;
const uint32_t FxOpSamplerLast = 177;

WinApplication* s_fxApp = nullptr;
// Setting fx_commit_light (default on): CommitChanges skips the pass's constant states.
bool s_fxCommitLight = true;

// The sampler registers (register set 3) of a shader's constant table: register -> name.
std::vector<std::pair<uint32_t, std::string>> shaderSamplers(const std::vector<uint8_t>& code)
{
    std::vector<std::pair<uint32_t, std::string>> out;
    Reader r{ code.data(), code.size() };
    const uint32_t token = r.at(4);
    if (!r.ok || (token & 0xffff) != 0xfffe || r.at(8) != 0x42415443)    // comment block holding "CTAB"
        return out;
    const size_t base = 12;
    const uint32_t count = r.at(base + 12), info = r.at(base + 16);
    for (uint32_t i = 0; i < count && i < 256 && r.ok; ++i)
    {
        const size_t c = base + info + 20 * i;
        const uint32_t nameOffset = r.at(c), w = r.at(c + 4);
        if ((w & 0xffff) != 3 || !r.ok)
            continue;
        const size_t start = base + nameOffset;
        size_t end = start;
        while (end < code.size() && code[end])
            ++end;
        if (start < code.size())
            out.emplace_back(w >> 16, std::string(reinterpret_cast<const char*>(code.data()) + start, end - start));
    }
    return out;
}

// The parameter an object state names (a texture assignment), or null.
FxParam* namedParam(FxEffect& fx, const FxState& s)
{
    auto it = fx.m_objects.find(s.object());
    if (it == fx.m_objects.end() || it->second.param.empty())
        return nullptr;
    if (it->second.paramIndex == -2)
        it->second.paramIndex = fx.paramIndex(it->second.param);
    const int i = it->second.paramIndex;
    return i >= 0 ? &fx.m_params[size_t(i)] : nullptr;
}

}

const char* g_fxPassName = nullptr;
const char* g_fxPassTechnique = nullptr;

namespace
{

// Effects without a family draw through the fixed-function stand-in (their shaders are not translated), which can
// leave models or textures missing: each effect and technique is logged once when it first draws that way.
void logStandIn(const FxEffect& fx)
{
    static std::set<std::string> s_logged;
    const std::string technique = fx.m_technique < fx.m_techniques.size() ? fx.m_techniques[fx.m_technique].name
                                                                          : std::string("?");
    const std::string key = fx.name() + "/" + std::to_string(fx.m_technique);
    if (s_logged.size() < 256 && s_logged.insert(key).second)
        pf::logInfo("d3dx9: effect %s technique %u (%s) draws through the fixed-function stand-in", fx.name().c_str(),
                    unsigned(fx.m_technique), technique.c_str());
}

// A family pass: its values into the effect's block, and the effect becomes the device's pass for the draws.
void applyFamily(FxEffect& fx, Device& device)
{
    g_fxPassName = fx.name().c_str();
    g_fxPassTechnique = fx.m_technique < fx.m_techniques.size() ? fx.m_techniques[fx.m_technique].name.c_str() : "?";
    if (fx.family() == FamilyNone || fx.block() == NoBlock)
    {
        static pf::LazyBool s_skipScreenBlur_setting;
        const bool s_skipScreenBlur = s_skipScreenBlur_setting.get("skip_screen_blur", true);
        if (s_skipScreenBlur && fx.m_isScreenEffect && fx.m_technique < 6)
        {
            device.setSkipOffscreenDraws(true);
            D3D_LOG_ONCE("d3dx9: offscreen IDI_SCREENEFFECT_FX blur/downscale passes skipped (setting skip_screen_blur)");
            return;
        }
        logStandIn(fx);
        return;
    }
    if (fx.family() == FamilyScreen)
    {
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon screen effects draw with cscreen_v / cscreen_f");
        return;
    }
    if (fx.family() == FamilyPip)
    {
        // Only the 'pip' techniques are the inset composite; the 'rvm' ones stay on the fixed-function stand-in.
        const bool pip = fx.m_technique < fx.m_techniques.size() && fx.m_techniques[fx.m_technique].name == "pip";
        if (!pip)
        {
            logStandIn(fx);
            return;
        }
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon picture-in-picture draws with cscreen_v / cpip_f");
        return;
    }
    Device* d = &device;
    const uint16_t id = fx.block();
    if (fx.family() == FamilyMask)
    {
        float s16[16];
        carbonBlockStore(d, id, CarbonWvp, fx.floatsPtr(fx.m_idx.wvp, 16, s16), 16);
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon FE mask effect draws with cmask_v / cmask_f");
        return;
    }
    // IDI_SKY_FX technique 0 (vs_3_0 / ps_3_0, what the PC uses: work/pctrace): its own programs; technique 1
    // (vs_1_1) stays in the world family below.
    static pf::LazyBool carbonSky_setting;
    const bool carbonSky = carbonSky_setting.get("carbon_sky", true);
    const FxName kind = fx.nameKind();
    fx.m_skyProcedural = kind == FxNameSky && fx.m_technique == 0 && carbonSky;
    if (fx.m_skyProcedural)
    {
        const uint8_t skyMode = uint8_t(1u | (inFrontend() ? 2u : 0u));
        if (skyMode != fx.m_lastMode)
        {
            memset(fx.m_slotRev, 0, sizeof(fx.m_slotRev));
            fx.m_lastMode = skyMode;
        }
        static pf::LazyFloat s_skyBrightness_setting;
        const float s_skyBrightness = s_skyBrightness_setting.get("sky_brightness", 1.75f, 0.1001f, 16.0f);
        static pf::LazyFloat s_skyFogScale_setting;
        const float s_skyFogScale = s_skyFogScale_setting.get("sky_fog_scale", 0.32f, 0.0f, 4.0f);
        float s16[16], s4[4], falloff[4], fog[4], skyPb[4], eye[4] = { 0, 0, 0, 1 }, time[4] = { 0, 0, 0, 0 };
        carbonBlockStore(d, id, CarbonWvp, fx.floatsPtr(fx.m_idx.wvp, 16, s16), 16);
        const float* rawFalloff = fx.floatsPtr(fx.m_idx.skyFogFalloff, 4, s4);
        falloff[0] = rawFalloff[0];
        falloff[1] = rawFalloff[1] - 250.0f;    // keep the moon clear of thick horizon haze without lifting the night sky
        falloff[2] = rawFalloff[2];
        falloff[3] = rawFalloff[3];
        carbonBlockStore(d, id, CarbonTextureOffset, falloff, 4);
        const float* rawFog = fx.floatsPtr(fx.m_idx.fogColour, 4, s4);
        fog[0] = rawFog[0] * s_skyFogScale;
        fog[1] = rawFog[1] * s_skyFogScale;
        fog[2] = rawFog[2] * s_skyFogScale;
        fog[3] = rawFog[3];
        carbonBlockStore(d, id, CarbonFragmentScale, fog, 4);
        const float* rawPb = fx.floatsPtr(fx.m_idx.powerBrightness, 4, s4);
        skyPb[0] = rawPb[0];
        skyPb[1] = rawPb[1] * s_skyBrightness;  // dark night sky with crisp moon + subtle clouds
        skyPb[2] = rawPb[2];
        skyPb[3] = rawPb[3];
        carbonBlockStore(d, id, CarbonPowerBrightness, skyPb, 4);
        const float* ep = fx.floatsPtr(fx.m_idx.localEyePos, 3, eye);
        if (ep != eye)
        {
            eye[0] = ep[0];
            eye[1] = ep[1];
            eye[2] = ep[2];
        }
        eye[3] = 1.0f;
        time[0] = fx.floatsPtr(fx.m_idx.timeTicker, 1, time)[0];
        carbonBlockStore(d, id, CarbonLocalEyePos, eye, 4);
        carbonBlockStore(d, id, CarbonDiffuseMin, time, 4);
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon sky technique 0 draws with csky_v / csky_f (setting carbon_sky)");
        return;
    }
    if (fx.family() == FamilyParticle)
    {
        // Techniques 0-2 (fuzzz, no_fuzzz): particles; 5-6: flares; 3-4 (streak_flares: motion streaks drawn with
        // cmWorldViewProj + cmPrevWorldViewProj, broken in fixed-function stand-in) are skipped cleanly.
        int kind = 0;
        if (fx.m_technique < fx.m_techniques.size())
        {
            FxTechnique& t = fx.m_techniques[fx.m_technique];
            if (t.particleKind < 0)
                t.particleKind = int8_t(t.name == "streak_flares" ? 2 : t.name == "flares" ? 1 : 0);
            kind = t.particleKind;
        }
        if (kind == 2)
        {
            device.setSkipDraws(true);
            return;
        }
        const bool flare = kind == 1;
        float s16[16], s4[4], mode[4] = { flare ? 1.0e9f : 0.65f, flare ? 1.85f : 2.0f, 0.0f, 0.0f };
        float ambient[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        carbonBlockStore(d, id, CarbonWvp, fx.floatsPtr(fx.m_idx.wvp, 16, s16), 16);
        carbonBlockStore(d, id, CarbonWorldView, fx.floatsPtr(fx.m_idx.worldView, 16, s16), 16);
        if (!flare)
        {
            carbonBlockStore(d, id, CarbonTextureOffset, fx.floatsPtr(fx.m_idx.texOffset, 4, s4), 4);
            if (fx.m_idx.ambientColour >= 0)
            {
                const float* ap = fx.floatsPtr(fx.m_idx.ambientColour, 3, ambient);
                // ps_1_1 constant registers hold [-1, 1].
                for (int i = 0; i < 3; ++i)
                    ambient[i] = ap[i] < -1.0f ? -1.0f : ap[i] > 1.0f ? 1.0f : ap[i];
                ambient[3] = 1.0f;
            }
            else
            {
                ambient[0] = ambient[1] = ambient[2] = 0.0f;
                ambient[3] = 1.0f;
            }
        }
        else
            carbonBlockStore(d, id, CarbonTextureOffset, s_zeroFloats, 4);
        carbonBlockStore(d, id, CarbonPowerBrightness, mode, 4);
        carbonBlockStore(d, id, CarbonFragmentScale, ambient, 4);
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon particles and flares draw with cparticle_v / cparticle_f (setting carbon_particles)");
        return;
    }
    if (fx.family() == FamilyUcap)
    {
        float s256[256];
        carbonBlockStore(d, id, CarbonWvp, fx.floatsPtr(fx.m_idx.wvp, 16, s256), 16);
        carbonBlockStore(d, id, CarbonBones, fx.floatsPtr(fx.m_idx.blendMatrices, 256, s256), 256);
        carbonBlockStore(d, id, CarbonPcaX, fx.floatsPtr(fx.m_idx.pcaX, 32, s256), 32);
        carbonBlockStore(d, id, CarbonPcaY, fx.floatsPtr(fx.m_idx.pcaY, 32, s256), 32);
        carbonBlockStore(d, id, CarbonPcaZ, fx.floatsPtr(fx.m_idx.pcaZ, 32, s256), 32);
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon UCAP faces (IDI_UCAP_FX) draw with cucap_v / cworld_f (setting carbon_bones)");
        return;
    }
    if (fx.family() == FamilyBone)
    {
        // IDI_WORLDBONE_FX: WorldViewProj and camBlendMatrices (16 matrices, rows as stored: worldbone_v's bone() is
        // the vs's dp4 against the blended matrix). Scale ambient from 0.5 (fullbright) by bone_brightness with gentle
        // view-angle shading so crew/drivers inside dark cars at night are naturally lit rather than glowing.
        static bool s_boneReady = false;
        static float s_boneHarmonic[40] = {};
        if (__builtin_expect(!s_boneReady, 0))
        {
            const float b = pf::Config::getFloat("bone_brightness", 0.58f, 0.1001f, 2.0f);
            s_boneHarmonic[0] = s_boneHarmonic[1] = s_boneHarmonic[2] = 0.5f * b;
            s_boneHarmonic[3] = 0.5f;
            s_boneReady = true;
        }
        static const float s_boneMin[4] = { 0.85f, 0.85f, 0.85f, 0.5f };
        static const float s_boneRange[4] = { 0.25f, 0.25f, 0.25f, 0.0f };
        float s256[256], eye[4] = { 0, 0, 0, 1 };
        const float* ep = fx.floatsPtr(fx.m_idx.localEyePos, 3, eye);
        if (ep != eye)
        {
            eye[0] = ep[0];
            eye[1] = ep[1];
            eye[2] = ep[2];
        }
        eye[3] = 1.0f;
        carbonBlockStore(d, id, CarbonWvp, fx.floatsPtr(fx.m_idx.wvp, 16, s256), 16);
        carbonBlockStore(d, id, CarbonBones, fx.floatsPtr(fx.m_idx.blendMatrices, 256, s256), 256);
        carbonBlockStore(d, id, CarbonLocalEyePos, eye, 4);
        carbonBlockStore(d, id, CarbonHarmonic, s_boneHarmonic, 40);
        carbonBlockStore(d, id, CarbonPowerBrightness, s_boneMin, 4);     // PDiffuseMin
        carbonBlockStore(d, id, CarbonFragmentScale, s_boneRange, 4);     // PDiffuseRange
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon skinned meshes (IDI_WORLDBONE_FX) draw with worldbone_v / world_f (setting carbon_bones)");
        return;
    }
    if (fx.family() == FamilyCar)
    {
        const bool fe = inFrontend();
        const uint8_t carMode = fe ? 1u : 0u;
        if (__builtin_expect(fx.m_fastValid && fx.m_lastMode == carMode
                             && fx.m_lastAppliedTech == fx.m_technique && fx.m_lastAppliedPass == fx.m_pass
                             && fx.m_lastLocalGen == fx.m_localNonWvpGen && fx.m_lastSharedGen == FxEffect::s_sharedNonWvpGen, 1))
        {
            const uint32_t rev = fx.paramRev(fx.m_idx.wvp);
            if (fx.m_slotRev[CarbonWvp] != rev)
            {
                fx.m_slotRev[CarbonWvp] = rev;
                float s16[16];
                carbonBlockStore(d, id, CarbonWvp, fx.floatsPtr(fx.m_idx.wvp, 16, s16), 16);
            }
            device.setEffectPass(&fx);
            return;
        }
        static pf::LazyFloat s_carBrightness_setting;
        const float s_carBrightness = s_carBrightness_setting.get("car_brightness", 1.20f, 0.1001f, 4.0f);
        static pf::LazyFloat s_feSceneBrightness_setting;
        const float s_feSceneBrightness = s_feSceneBrightness_setting.get("fe_scene_brightness", 1.35f, 0.1001f, 4.0f);
        const float carBright = fe ? s_carBrightness * s_feSceneBrightness : s_carBrightness;
        if (__builtin_expect(carMode != fx.m_lastMode, 0))
        {
            memset(fx.m_slotRev, 0, sizeof(fx.m_slotRev));
            fx.m_lastMode = carMode;
        }
        fx.m_diffuseStage = 1;
        fx.m_envStage = -1;
        if (fx.m_technique < fx.m_techniques.size() && fx.m_pass < fx.m_techniques[fx.m_technique].passes.size())
        {
            FxPass& pass = fx.m_techniques[fx.m_technique].passes[fx.m_pass];
            if (pass.diffuseStage < 0 || pass.envStage < -1 || !pass.samplersParsed)
            {
                const bool isCarBodyFx = (fx.name() == "IDI_CAR_FX");
                uint8_t stage = 1;
                int8_t envStage = -1;
                for (const std::pair<uint32_t, std::string>& s : pass.samplers)
                {
                    if (s.second == "DIFFUSEMAP_SAMPLER" && s.first < render::MaxSamplers)
                        stage = uint8_t(s.first);
                    if (isCarBodyFx && s.second == "ENVIROMAP_SAMPLER" && s.first < render::MaxSamplers)
                        envStage = int8_t(s.first);
                }
                if (pass.samplersParsed)
                {
                    pass.diffuseStage = int8_t(stage);
                    pass.envStage = envStage;
                }
                fx.m_diffuseStage = stage;
                fx.m_envStage = envStage;
            }
            else
            {
                fx.m_diffuseStage = uint8_t(pass.diffuseStage);
                fx.m_envStage = pass.envStage;
            }
        }
        float s40[40];
        auto storeIfChanged = [&](CarbonSlot slot, int16_t paramIdx, uint32_t n)
        {
            const uint32_t rev = fx.paramRev(paramIdx);
            if (fx.m_slotRev[slot] != rev)
            {
                fx.m_slotRev[slot] = rev;
                carbonBlockStore(d, id, slot, fx.floatsPtr(paramIdx, n, s40), n);
            }
        };
        storeIfChanged(CarbonWvp, fx.m_idx.wvp, 16);
        storeIfChanged(CarbonHarmonic, fx.m_idx.harmonic, 40);
        {
            const uint32_t rev = fx.paramRev(fx.m_idx.localEyePos);
            if (fx.m_slotRev[CarbonLocalEyePos] != rev)
            {
                fx.m_slotRev[CarbonLocalEyePos] = rev;
                float eye[4] = { 0, 0, 0, 1 };
                const float* ep = fx.floatsPtr(fx.m_idx.localEyePos, 3, eye);
                if (ep != eye)
                {
                    eye[0] = ep[0];
                    eye[1] = ep[1];
                    eye[2] = ep[2];
                }
                eye[3] = 1.0f;
                fx.m_carEyeDistSq = eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2];
                carbonBlockStore(d, id, CarbonLocalEyePos, eye, 4);
            }
        }
        {
            const uint32_t rev = fx.paramRev(fx.m_idx.diffuseMin);
            if (fx.m_slotRev[CarbonDiffuseMin] != rev)
            {
                fx.m_slotRev[CarbonDiffuseMin] = rev;
                float diffMin[4];
                const float* rawDiffMin = fx.floatsPtr(fx.m_idx.diffuseMin, 4, diffMin);
                diffMin[0] = rawDiffMin[0] * carBright;
                diffMin[1] = rawDiffMin[1] * carBright;
                diffMin[2] = rawDiffMin[2] * carBright;
                diffMin[3] = rawDiffMin[3];
                carbonBlockStore(d, id, CarbonDiffuseMin, diffMin, 4);
            }
        }
        {
            const uint32_t rev = fx.paramRev(fx.m_idx.diffuseRange);
            if (fx.m_slotRev[CarbonDiffuseRange] != rev)
            {
                fx.m_slotRev[CarbonDiffuseRange] = rev;
                float diffRange[4];
                const float* rawDiffRange = fx.floatsPtr(fx.m_idx.diffuseRange, 4, diffRange);
                diffRange[0] = rawDiffRange[0] * carBright;
                diffRange[1] = rawDiffRange[1] * carBright;
                diffRange[2] = rawDiffRange[2] * carBright;
                diffRange[3] = rawDiffRange[3];
                carbonBlockStore(d, id, CarbonDiffuseRange, diffRange, 4);
            }
        }
        storeIfChanged(CarbonPowers, fx.m_idx.powers, 4);
        storeIfChanged(CarbonClampAndScales, fx.m_idx.clampAndScales, 4);
        storeIfChanged(CarbonVinylScales, fx.m_idx.vinylScales, 4);
        {
            const uint32_t rev = fx.paramRev(fx.m_idx.flakes);
            if (fx.m_slotRev[CarbonTextureOffset] != rev)
            {
                fx.m_slotRev[CarbonTextureOffset] = rev;
                float flakes[4];
                const float* rawFlakes = fx.floatsPtr(fx.m_idx.flakes, 4, flakes);
                flakes[0] = rawFlakes[0];
                flakes[1] = rawFlakes[1];
                flakes[2] = rawFlakes[2] * carBright;
                flakes[3] = rawFlakes[3] * carBright;
                carbonBlockStore(d, id, CarbonTextureOffset, flakes, 4);
            }
        }
        fx.m_carReflectActive = false;
        if (fx.m_envStage >= 0)
        {
            // Setting car_reflect_dist (metres, default 22.0; 0 = unlimited): skip cube reflections on
            // distant opponent/traffic cars while keeping full reflections on the player car and garage showcase.
            static pf::LazyFloat s_carReflectDist_setting;
            const float reflectDist = s_carReflectDist_setting.get("car_reflect_dist", 22.0f, 0.0f, 10000.0f);
            if (reflectDist <= 0.0f || fx.m_carEyeDistSq <= reflectDist * reflectDist)
            {
                const uint32_t r0 = fx.paramRev(fx.m_idx.envmapMin);
                const uint32_t r1 = fx.paramRev(fx.m_idx.envmapRange);
                const uint32_t r2 = fx.paramRev(fx.m_idx.clampAndScales);
                if (!fx.m_carEnvValid || r0 != fx.m_lastEnvRev[0] || r1 != fx.m_lastEnvRev[1] || r2 != fx.m_lastEnvRev[2])
                {
                    fx.m_lastEnvRev[0] = r0;
                    fx.m_lastEnvRev[1] = r1;
                    fx.m_lastEnvRev[2] = r2;
                    fx.m_carEnvValid = true;
                    float envMinTmp[4], envRangeTmp[4], clampTmp[4];
                    const float* envMin = fx.floatsPtr(fx.m_idx.envmapMin, 4, envMinTmp);
                    const float* envRange = fx.floatsPtr(fx.m_idx.envmapRange, 4, envRangeTmp);
                    const float* clampScales = fx.floatsPtr(fx.m_idx.clampAndScales, 4, clampTmp);
                    const float clampY = std::max(0.0f, std::min(1.0f, clampScales[1]));
                    const float envScale = clampY * clampScales[3];
                    bool nonZero = false;
                    for (int i = 0; i < 3; ++i)
                    {
                        const float lo = std::max(0.0f, std::min(1.0f, envMin[i]));
                        const float hi = std::max(0.0f, std::min(1.0f, envMin[i] + envRange[i] * envScale));
                        if (lo > 0.005f || hi > 0.005f)
                        {
                            nonZero = true;
                            break;
                        }
                    }
                    fx.m_carEnvNonZero = nonZero;
                }
                fx.m_carReflectActive = fx.m_carEnvNonZero;
                if (fx.m_carReflectActive)
                {
                    storeIfChanged(CarbonWorldView, fx.m_idx.worldView, 16);
                    storeIfChanged(CarbonPowerBrightness, fx.m_idx.envmapMin, 4);
                    storeIfChanged(CarbonFragmentScale, fx.m_idx.envmapRange, 4);
                }
            }
        }
        fx.m_lastLocalGen = fx.m_localNonWvpGen;
        fx.m_lastSharedGen = FxEffect::s_sharedNonWvpGen;
        fx.m_lastAppliedTech = fx.m_technique;
        fx.m_lastAppliedPass = fx.m_pass;
        fx.m_fastValid = (fx.m_technique < fx.m_techniques.size()
                          && fx.m_pass < fx.m_techniques[fx.m_technique].passes.size()
                          && fx.m_techniques[fx.m_technique].passes[fx.m_pass].samplersParsed);
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon car effect draws with ccar_v / ccar_f (+ cube reflections)");
        return;
    }
    static const float s_scaleOne[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    static const float s_scaleTwo[4] = { 2.0f, 0.0f, 0.0f, 0.0f };
    const bool feWorld = inFrontend();
    const uint8_t worldMode = feWorld ? 2u : 0u;
    if (__builtin_expect(fx.m_fastValid && fx.m_lastMode == worldMode
                         && fx.m_lastAppliedTech == fx.m_technique && fx.m_lastAppliedPass == fx.m_pass
                         && fx.m_lastLocalGen == fx.m_localNonWvpGen && fx.m_lastSharedGen == FxEffect::s_sharedNonWvpGen, 1))
    {
        const uint32_t rev = fx.paramRev(fx.m_idx.wvp);
        if (fx.m_slotRev[CarbonWvp] != rev)
        {
            fx.m_slotRev[CarbonWvp] = rev;
            float s16[16];
            carbonBlockStore(d, id, CarbonWvp, fx.floatsPtr(fx.m_idx.wvp, 16, s16), 16);
        }
        device.setEffectPass(&fx);
        return;
    }
    static pf::LazyFloat s_worldBrightness_setting;
    const float s_worldBrightness = s_worldBrightness_setting.get("world_brightness", 1.80f, 0.1001f, 8.0f);
    static pf::LazyFloat s_feWorldBrightness_setting;
    const float s_feWorldBrightness = s_feWorldBrightness_setting.get("fe_scene_brightness", 1.35f, 0.1001f, 4.0f);
    const float feMult = feWorld ? s_feWorldBrightness : 1.0f;
    if (__builtin_expect(worldMode != fx.m_lastMode, 0))
    {
        memset(fx.m_slotRev, 0, sizeof(fx.m_slotRev));
        fx.m_lastMode = worldMode;
        fx.m_lastHeadlightProjects = -1;
    }
    float s16[16], s4a[4], s4b[4];
    {
        const uint32_t rev = fx.paramRev(fx.m_idx.wvp);
        if (fx.m_slotRev[CarbonWvp] != rev)
        {
            fx.m_slotRev[CarbonWvp] = rev;
            carbonBlockStore(d, id, CarbonWvp, fx.floatsPtr(fx.m_idx.wvp, 16, s16), 16);
        }
    }
    static pf::LazyBool s_debugOffset_setting;
    const bool s_debugOffset = s_debugOffset_setting.get("debug_texoffset", false);
    {
        const uint32_t rev = fx.paramRev(fx.m_idx.texOffset);
        if (fx.m_slotRev[CarbonTextureOffset] != rev || __builtin_expect(s_debugOffset, 0))
        {
            fx.m_slotRev[CarbonTextureOffset] = rev;
            const float* offset = fx.floatsPtr(fx.m_idx.texOffset, 4, s4a);
            if (__builtin_expect(s_debugOffset, 0))
            {
                static uint32_t s_commits = 0, s_nonzero = 0;
                static float s_last[4] = {};
                static const char* s_lastName = "";
                static uint32_t s_lastTechnique = 0;
                ++s_commits;
                if (offset[0] != 0.0f || offset[1] != 0.0f)
                {
                    ++s_nonzero;
                    memcpy(s_last, offset, sizeof(s_last));
                    s_lastName = fx.name().c_str();
                    s_lastTechnique = fx.m_technique;
                }
                if (s_commits >= 2000)
                {
                    pf::logInfo("debug_texoffset: %u of %u world commits with a texture offset, last %s t%u (%g, %g, %g, %g)",
                                s_nonzero, s_commits, s_lastName, s_lastTechnique, double(s_last[0]), double(s_last[1]),
                                double(s_last[2]), double(s_last[3]));
                    s_commits = s_nonzero = 0;
                }
            }
            carbonBlockStore(d, id, CarbonTextureOffset, offset, 4);
        }
    }
    // Every Carbon .fx declares shared cvVertexPowerBrightness from global.h even when its shaders ignore it:
    // IDI_WORLDREFLECT_FX (dryroad t2/t5) hardcodes pow(colour, 1.3) * 2.0, IDI_WORLDPRELIT_FX passes colour through
    // with mul_x2 in the pixel shader, and IDI_SKY_FX t1 passes colour with alpha 0.5. Check those before reading
    // cvVertexPowerBrightness so streets and prelit lamps/neon are not crushed ~7x by pow(c, 2.0) * 0.6.
    const bool constantPb = (kind == FxNameWorldReflect || kind == FxNameWorldPrelit || kind == FxNameSky || fx.m_idx.powerBrightness < 0);
    const uint32_t pbRev = constantPb ? 1u : fx.paramRev(fx.m_idx.powerBrightness);
    if (fx.m_slotRev[CarbonPowerBrightness] != pbRev)
    {
        fx.m_slotRev[CarbonPowerBrightness] = pbRev;
        if (constantPb)
        {
            const bool reflect = kind == FxNameWorldReflect;
            s4b[0] = reflect ? 1.18f : 1.0f;
            s4b[1] = (reflect ? 2.35f : 1.0f) * (kind == FxNameSky ? 1.0f : feMult);
            s4b[2] = kind == FxNameSky ? 1.0f : 0.0f;
            s4b[3] = kind == FxNameSky ? 0.5f : 0.0f;
        }
        else
        {
            const float* rawPb = fx.floatsPtr(fx.m_idx.powerBrightness, 4, s4b);
            s4b[0] = rawPb[0] > 1.0f ? (1.0f + (rawPb[0] - 1.0f) * 0.38f) : rawPb[0];
            s4b[1] = rawPb[1] * s_worldBrightness * feMult;
            s4b[2] = rawPb[2];
            s4b[3] = rawPb[3];
        }
        carbonBlockStore(d, id, CarbonPowerBrightness, s4b, 4);
    }
    if (fx.m_slotRev[CarbonFragmentScale] != 1u)
    {
        fx.m_slotRev[CarbonFragmentScale] = 1u;
        const float* scale = (constantPb && kind == FxNameWorldPrelit) ? s_scaleTwo : s_scaleOne;
        carbonBlockStore(d, id, CarbonFragmentScale, scale, 4);
    }
    // The projected headlight: the techniques the Vita preset selects (IDI_WORLD_FX / IDI_WORLDNORMALMAP_FX 3,
    // IDI_WORLDREFLECT_FX 5) add HEADLIGHT_SAMPLER_OLD (stage 1, projected by cmHeadlight1WVP) times
    // HEADLIGHT_CLIP_SAMPLER (stage 2) times headlight_colour_scale.x; cworldhl programs while the pass has them.
    bool projects = false;
    if (fx.m_technique < fx.m_techniques.size() && fx.m_pass < fx.m_techniques[fx.m_technique].passes.size())
    {
        FxPass& pass = fx.m_techniques[fx.m_technique].passes[fx.m_pass];
        if (pass.headlight < 0 || !pass.samplersParsed)
        {
            for (const std::pair<uint32_t, std::string>& s : pass.samplers)
                projects |= s.first == 1 && s.second == "HEADLIGHT_SAMPLER_OLD";
            if (pass.samplersParsed)
                pass.headlight = projects ? 1 : 0;
        }
        else
            projects = pass.headlight != 0;
    }
    const int8_t projState = (projects && fx.m_idx.headlightWvp >= 0) ? 1 : 0;
    if (projState != fx.m_lastHeadlightProjects)
    {
        fx.m_lastHeadlightProjects = projState;
        fx.m_slotRev[CarbonHeadlightWvp] = 0;
        fx.m_slotRev[CarbonHeadlight] = 0;
    }
    if (projState)
    {
        static uint32_t s_commits = 0;
        static pf::LazyInt s_every_setting;
        const uint32_t s_every = uint32_t(s_every_setting.get("debug_headlight", 0));
        const bool logHl = __builtin_expect(s_commits++ == 0 || (s_every && s_commits % s_every == 0), 0);
        const uint32_t hlWvpRev = fx.paramRev(fx.m_idx.headlightWvp);
        const uint32_t hlScaleRev = fx.paramRev(fx.m_idx.headlightScale);
        const float* headlightWvp = nullptr;
        if (fx.m_slotRev[CarbonHeadlightWvp] != hlWvpRev || logHl)
        {
            fx.m_slotRev[CarbonHeadlightWvp] = hlWvpRev;
            headlightWvp = fx.floatsPtr(fx.m_idx.headlightWvp, 16, s16);
            carbonBlockStore(d, id, CarbonHeadlightWvp, headlightWvp, 16);
        }
        if (fx.m_slotRev[CarbonHeadlight] != hlScaleRev || logHl)
        {
            fx.m_slotRev[CarbonHeadlight] = hlScaleRev;
            const float* rawHeadlight = fx.floatsPtr(fx.m_idx.headlightScale, 4, s4a);
            const float headlight[4] = { rawHeadlight[0] * 1.35f, rawHeadlight[1], rawHeadlight[2], rawHeadlight[3] };
            carbonBlockStore(d, id, CarbonHeadlight, headlight, 4);
            if (logHl && headlightWvp)
                pf::logInfo("d3dx9: headlight (%s t%u): colour scale %g, projection row 0 (%.3f %.3f %.3f %.3f)",
                            fx.name().c_str(), unsigned(fx.m_technique), double(headlight[0]), double(headlightWvp[0]),
                            double(headlightWvp[1]), double(headlightWvp[2]), double(headlightWvp[3]));
        }
    }
    else if (fx.m_slotRev[CarbonHeadlight] != 1u)
    {
        fx.m_slotRev[CarbonHeadlight] = 1u;
        carbonBlockStore(d, id, CarbonHeadlight, s_zeroFloats, 4);
    }
    static pf::LazyInt s_everyGuard_setting;
    fx.m_lastLocalGen = fx.m_localNonWvpGen;
    fx.m_lastSharedGen = FxEffect::s_sharedNonWvpGen;
    fx.m_lastAppliedTech = fx.m_technique;
    fx.m_lastAppliedPass = fx.m_pass;
    fx.m_fastValid = (!s_debugOffset && s_everyGuard_setting.get("debug_headlight", 0) == 0
                      && fx.m_technique < fx.m_techniques.size()
                      && fx.m_pass < fx.m_techniques[fx.m_technique].passes.size()
                      && fx.m_techniques[fx.m_technique].passes[fx.m_pass].samplersParsed);
    device.setEffectPass(&fx);
    D3D_LOG_ONCE("d3dx9: Carbon world effects draw with cworld_v / cworld_f (setting carbon_shaders)");
}

// full: BeginPass, every state of the pass. Otherwise CommitChanges: as D3DX, only what depends on parameters (the
// sampler textures and the family's constants); the pass's constant states are already on the device (run 151:
// re-applying them on every commit took ~5 % of the game thread).
void applyPass(FxEffect& fx, const x86::CPU& constCpu, bool full)
{
    if (!s_fxApp || !fx.device() || fx.device()->kind() != KindDevice || fx.m_technique >= fx.m_techniques.size())
        return;
    FxTechnique& technique = fx.m_techniques[fx.m_technique];
    if (fx.m_pass >= technique.passes.size())
        return;
    FxPass& pass = technique.passes[fx.m_pass];
    Device& device = *static_cast<Device*>(fx.device());
    x86::CPU& cpu = const_cast<x86::CPU&>(constCpu);
    static pf::LazyBool s_commitCache_setting;
    const bool s_commitCache = s_commitCache_setting.get("fx_commit_cache", true);
    if (!full && pass.samplersParsed && s_fxCommitLight && s_commitCache)
    {
        if (!pass.commitCached)
        {
            // The same sequence as the uncached path below, with the parameter lookups done once.
            pass.commitTextures.clear();
            for (const FxState& s : pass.states)
                if (s.op == FxOpSamplerTexture && s.index < 16)
                {
                    if (FxParam* texture = namedParam(fx, s))
                        pass.commitTextures.emplace_back(s.index, int(texture - fx.m_params.data()));
                }
            for (size_t k = 0; k < pass.samplers.size(); ++k)
            {
                const int i = pass.samplerParams[k];
                const uint32_t stage = pass.samplers[k].first;
                if (i < 0 || stage >= 16)
                    continue;
                int texture = -1;
                for (const FxState& ss : fx.m_params[size_t(i)].sampler)
                    if (ss.op == FxOpSamplerTexture)
                    {
                        if (FxParam* t = namedParam(fx, ss))
                            texture = int(t - fx.m_params.data());
                    }
                pass.commitTextures.emplace_back(stage, texture);
            }
            pass.commitCached = true;
        }
        for (const std::pair<uint32_t, int>& t : pass.commitTextures)
            device.SetTexture(s_fxApp, cpu, t.first, t.second >= 0 ? fx.m_params[size_t(t.second)].tex() : nullptr);
        applyFamily(fx, device);
        return;
    }
    if (!full && pass.samplersParsed && s_fxCommitLight)
    {
        for (const FxState& s : pass.states)
            if (s.op == FxOpSamplerTexture && s.index < 16)
            {
                if (FxParam* texture = namedParam(fx, s))
                    device.SetTexture(s_fxApp, cpu, s.index, texture->tex());
            }
        for (size_t k = 0; k < pass.samplers.size(); ++k)
        {
            const int i = pass.samplerParams[k];
            const uint32_t stage = pass.samplers[k].first;
            if (i < 0 || stage >= 16)
                continue;
            Object* texture = nullptr;
            for (const FxState& ss : fx.m_params[size_t(i)].sampler)
                if (ss.op == FxOpSamplerTexture)
                {
                    if (FxParam* t = namedParam(fx, ss))
                        texture = t->tex();
                }
            device.SetTexture(s_fxApp, cpu, stage, texture);
        }
        applyFamily(fx, device);
        return;
    }
    // Carbon sets stage 0 to DISABLE for its shader draws (run 28's dump: colour and alpha op 1), which the real
    // pixel shaders ignore; the fixed-function stand-in would then draw the vertex colour only (solid blocks for the
    // text). Until the shaders are translated, a pass draws texture x vertex colour.
    enum : DWORD { TssColorOp = 1, TssColorArg1 = 2, TssColorArg2 = 3, TssAlphaOp = 4, TssAlphaArg1 = 5,
                   TssAlphaArg2 = 6, TopModulate = 4, TaDiffuse = 0, TaTexture = 2 };
    device.SetTextureStageState(s_fxApp, cpu, 0, TssColorOp, TopModulate);
    device.SetTextureStageState(s_fxApp, cpu, 0, TssColorArg1, TaTexture);
    device.SetTextureStageState(s_fxApp, cpu, 0, TssColorArg2, TaDiffuse);
    device.SetTextureStageState(s_fxApp, cpu, 0, TssAlphaOp, TopModulate);
    device.SetTextureStageState(s_fxApp, cpu, 0, TssAlphaArg1, TaTexture);
    device.SetTextureStageState(s_fxApp, cpu, 0, TssAlphaArg2, TaDiffuse);
    if (!pass.compiledBuilt)
    {
        pass.compiled.clear();
        for (size_t k = 0; k < pass.states.size(); ++k)
        {
            const FxState& s = pass.states[k];
            if (s.t.cls != ClassObject && s.value.size() >= 4)
            {
                uint32_t v;
                memcpy(&v, s.value.data(), 4);
                if (!s.preshader.empty())
                    D3D_LOG_ONCE("d3dx9: pass states computed by preshaders are not evaluated yet");
                else if (s.op < 103)
                    pass.compiled.push_back({ 0, FxRenderState[s.op], 0, v });
                else if (s.op < 121)
                {
                    if (s.index < 8)
                        pass.compiled.push_back({ 1, FxStageState[s.op - 103], s.index, v });
                }
                else if (s.op >= FxOpSamplerFirst && s.op <= FxOpSamplerLast && s.index < 16)
                    pass.compiled.push_back({ 2, s.op - FxOpSamplerFirst + 1, s.index, v });
            }
            if (s.op == FxOpSamplerTexture && s.index < 16)
            {
                if (FxParam* texture = namedParam(fx, s))
                    pass.compiled.push_back({ 4, s.index, uint32_t(texture - fx.m_params.data()), 0 });
            }
            if (s.op == FxOpPixelShader && s.t.cls == ClassObject)
            {
                auto code = fx.m_objects.find(s.object());
                if (code != fx.m_objects.end())
                {
                    if (!pass.samplersParsed)
                    {
                        pass.samplers = shaderSamplers(code->second.data);
                        pass.samplerParams.clear();
                        for (const std::pair<uint32_t, std::string>& sampler : pass.samplers)
                            pass.samplerParams.push_back(fx.paramIndex(sampler.second));
                        pass.samplersParsed = true;
                    }
                    for (size_t j = 0; j < pass.samplers.size(); ++j)
                    {
                        const uint32_t stage = pass.samplers[j].first;
                        const int i = pass.samplerParams[j];
                        if (i < 0 || stage >= 16)
                            continue;
                        const FxParam& p = fx.m_params[size_t(i)];
                        uint32_t texIdx = 0xffffffffu;
                        for (const FxState& ss : p.sampler)
                        {
                            if (ss.op == FxOpSamplerTexture)
                            {
                                if (FxParam* t = namedParam(fx, ss))
                                    texIdx = uint32_t(t - fx.m_params.data());
                            }
                            else if (ss.t.cls != ClassObject && ss.value.size() >= 4)
                            {
                                if (!ss.preshader.empty())
                                    D3D_LOG_ONCE("d3dx9: pass states computed by preshaders are not evaluated yet");
                                else
                                {
                                    uint32_t v;
                                    memcpy(&v, ss.value.data(), 4);
                                    if (ss.op < 103)
                                        pass.compiled.push_back({ 0, FxRenderState[ss.op], 0, v });
                                    else if (ss.op < 121)
                                    {
                                        if (ss.index < 8)
                                            pass.compiled.push_back({ 1, FxStageState[ss.op - 103], ss.index, v });
                                    }
                                    else if (ss.op >= FxOpSamplerFirst && ss.op <= FxOpSamplerLast)
                                        pass.compiled.push_back({ 2, ss.op - FxOpSamplerFirst + 1, stage, v });
                                }
                            }
                        }
                        pass.compiled.push_back({ 4, stage, texIdx, 0 });
                    }
                }
            }
        }
        pass.compiledBuilt = true;
    }
    for (const FxPass::Compiled& c : pass.compiled)
    {
        if (c.kind == 0)
            device.SetRenderState(s_fxApp, cpu, c.a, c.v);
        else if (c.kind == 1)
            device.SetTextureStageState(s_fxApp, cpu, c.b, c.a, c.v);
        else if (c.kind == 2)
            device.SetSamplerState(s_fxApp, cpu, c.b, c.a, c.v);
        else
            device.SetTexture(s_fxApp, cpu, c.a, c.b != 0xffffffffu ? fx.m_params[c.b].tex() : nullptr);
    }
    applyFamily(fx, device);
}

reg32 BeginPass(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 pass = arg(cpu, 1);
    if (fx.m_technique >= fx.m_techniques.size() || pass >= fx.m_techniques[fx.m_technique].passes.size())
        return D3DERR_INVALIDCALL;
    fx.m_pass = pass;
    D3D_LOG_ONCE("d3dx9: effect passes begin (no shader translation yet: draws use the fixed-function path with the "
                 "passes' states and sampler textures)");
    applyPass(fx, cpu, true);
    return D3D_OK;
}

reg32 CommitChanges(FxEffect& fx, const x86::CPU& cpu)
{
    applyPass(fx, cpu, false);
    return D3D_OK;
}

reg32 EndPass(FxEffect& fx, const x86::CPU&)
{
    fx.m_pass = 0xffffffff;
    fx.leaveDevice();
    g_fxPassName = nullptr;
    return D3D_OK;
}

reg32 End(FxEffect& fx, const x86::CPU&)
{
    fx.m_pass = 0xffffffff;
    fx.leaveDevice();
    g_fxPassName = nullptr;
    fx.m_begun = false;
    return D3D_OK;
}

reg32 GetDevice(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 out = arg(cpu, 1);
    if (!out || !fx.device())
        return D3DERR_INVALIDCALL;
    fx.device()->addRef();
    st(out, fx.device()->guest());
    return D3D_OK;
}

reg32 Ok(FxEffect&, const x86::CPU&)
{
    return D3D_OK;
}

// ID3DXBaseEffect + ID3DXEffect of d3dx9_30, in vtable order (after IUnknown's three).
const FxEntry s_entries[] = {
    { "GetDesc", 2, GetDesc }, { "GetParameterDesc", 3, GetParameterDesc },
    { "GetTechniqueDesc", 3, GetTechniqueDesc }, { "GetPassDesc", 3, GetPassDesc },
    { "GetFunctionDesc", 3, nullptr }, { "GetParameter", 3, GetParameter },
    { "GetParameterByName", 3, GetParameterByName }, { "GetParameterBySemantic", 3, GetParameterBySemantic },
    { "GetParameterElement", 3, nullptr }, { "GetTechnique", 2, GetTechnique },
    { "GetTechniqueByName", 2, GetTechniqueByName }, { "GetPass", 3, GetPass }, { "GetPassByName", 3, GetPassByName },
    { "GetFunction", 2, GetFunction }, { "GetFunctionByName", 2, GetFunction },
    { "GetAnnotation", 3, GetAnnotation }, { "GetAnnotationByName", 3, GetAnnotationByName },
    { "SetValue", 4, SetValue }, { "GetValue", 4, GetValue }, { "SetBool", 3, SetBool }, { "GetBool", 3, GetBool },
    { "SetBoolArray", 4, SetBoolArray }, { "GetBoolArray", 4, GetBoolArray }, { "SetInt", 3, SetInt },
    { "GetInt", 3, GetInt }, { "SetIntArray", 4, SetIntArray }, { "GetIntArray", 4, GetIntArray },
    { "SetFloat", 3, SetFloat }, { "GetFloat", 3, GetFloat }, { "SetFloatArray", 4, SetFloatArray },
    { "GetFloatArray", 4, GetFloatArray }, { "SetVector", 3, SetVector }, { "GetVector", 3, GetVector },
    { "SetVectorArray", 4, SetVectorArray }, { "GetVectorArray", 4, GetVectorArray },
    { "SetMatrix", 3, SetMatrix }, { "GetMatrix", 3, GetMatrix }, { "SetMatrixArray", 4, SetMatrixArray },
    { "GetMatrixArray", 4, GetMatrixArray }, { "SetMatrixPointerArray", 4, SetMatrixPointerArray },
    { "GetMatrixPointerArray", 4, GetMatrixPointerArray }, { "SetMatrixTranspose", 3, SetMatrixTranspose },
    { "GetMatrixTranspose", 3, GetMatrixTranspose }, { "SetMatrixTransposeArray", 4, SetMatrixTransposeArray },
    { "GetMatrixTransposeArray", 4, GetMatrixTransposeArray },
    { "SetMatrixTransposePointerArray", 4, SetMatrixTransposePointerArray },
    { "GetMatrixTransposePointerArray", 4, GetMatrixTransposePointerArray },
    { "SetString", 3, nullptr }, { "GetString", 3, nullptr }, { "SetTexture", 3, SetTexture },
    { "GetTexture", 3, GetTexture }, { "GetPixelShader", 3, GetShader }, { "GetVertexShader", 3, GetShader },
    { "SetArrayRange", 4, SetArrayRange },
    { "GetPool", 2, GetPool }, { "SetTechnique", 2, SetTechnique }, { "GetCurrentTechnique", 1, GetCurrentTechnique },
    { "ValidateTechnique", 2, ValidateTechnique }, { "FindNextValidTechnique", 3, FindNextValidTechnique },
    { "IsParameterUsed", 3, IsParameterUsed }, { "Begin", 3, Begin }, { "BeginPass", 2, BeginPass },
    { "CommitChanges", 1, CommitChanges }, { "EndPass", 1, EndPass }, { "End", 1, End },
    { "GetDevice", 2, GetDevice }, { "OnLostDevice", 1, Ok }, { "OnResetDevice", 1, Ok },
    { "SetStateManager", 2, nullptr }, { "GetStateManager", 2, nullptr }, { "BeginParameterBlock", 1, nullptr },
    { "EndParameterBlock", 1, nullptr }, { "ApplyParameterBlock", 2, nullptr },
    { "DeleteParameterBlock", 2, nullptr }, { "CloneEffect", 3, nullptr }, { "SetRawValue", 5, nullptr },
};
const uint32_t EntryCount = sizeof(s_entries) / sizeof(s_entries[0]);
static_assert(sizeof(s_entries) / sizeof(s_entries[0]) == 76, "ID3DXEffect of d3dx9_30: 79 slots with IUnknown");

// The guest-callable method of entry I: stdcall, pops the return address and its arguments.
template< uint32_t I >
void call(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    const FxEntry& e = s_entries[I];
    FxEffect* fx = self(cpu);
    if (!fx)
        cpu.eax = D3DERR_INVALIDCALL;
    else if (!e.method)
    {
        logOnce(e.name);
        cpu.eax = E_NOTIMPL_;
    }
    else
        cpu.eax = e.method(*fx, cpu);
    cpu.esp += 4 + 4 * e.args;
}

template< uint32_t... I >
struct Indices {};
template< uint32_t N, uint32_t... I >
struct MakeIndices : MakeIndices< N - 1, N - 1, I... > {};
template< uint32_t... I >
struct MakeIndices< 0, I... > { typedef Indices< I... > type; };

template< uint32_t... I >
void buildTable(WinApplication* app, Indices< I... >)
{
    static const MethodEntry table[] = {
        D3D_NAMED("QueryInterface", Object, QueryInterface), D3D_NAMED("AddRef", Object, AddRef),
        D3D_NAMED("Release", Object, Release),
        { s_entries[I].name, &call< I > }...
    };
    buildInterface(app, KindFxEffect, "ID3DXEffect", table, sizeof(table) / sizeof(table[0]));
}

}

void initFxInterfaces(WinApplication* app)
{
    s_fxApp = app;
    s_fxCommitLight = pf::Config::getBool("fx_commit_light", true);
    buildTable(app, MakeIndices< EntryCount >::type());
}

HRESULT createFxEffect(WinApplication* app, x86::CPU& cpu, reg32 device, reg32 resource, reg32 pool, reg32* effect)
{
    initInterfaces(app);
    const std::string name = resource > 0xffff ? guestString(resource, 63) : "#" + std::to_string(resource);
    // RT_RCDATA resource of NFSC.exe (the only module with effects).
    const reg32 info = kernel32::FindResourceA(app, cpu, 0, resource, 10);
    const reg32 data = info ? kernel32::LoadResource(app, cpu, 0, info) : 0;
    const reg32 size = info ? kernel32::SizeofResource(app, cpu, 0, info) : 0;
    if (!data || !size)
    {
        pf::logError("d3dx9: effect %s: no RCDATA resource of that name", name.c_str());
        return E_FAIL;
    }
    Object* d = lookup(device);
    Object* p = pool ? lookup(pool) : nullptr;
    FxEffect* fx = new FxEffect(d, p && p->kind() == KindEffectPool ? p : nullptr, name);
    if (!fx->parse(g_guestBase + data, size))
    {
        pf::logError("d3dx9: effect %s: %u bytes do not parse as fx_2_0", name.c_str(), unsigned(size));
        delete fx;
        return E_FAIL;
    }
    fx->joinPool();
    fx->describe();
    *effect = publish(app, fx);
    return D3D_OK;
}

FxEffect* fxLookup(x86::reg32 guest)
{
    Object* o = guest ? lookup(guest) : nullptr;
    return o && o->kind() == KindFxEffect ? static_cast<FxEffect*>(o) : nullptr;
}

void fxSetMatrixDirect(FxEffect* fx, x86::reg32 handle, const float m[16])
{
    if (!fx || !handle)
        return;
    FxParam* p = fx->param(handle);
    if (!p)
        return;
    std::vector<uint8_t>& v = p->v();
    if (__builtin_expect(p->t.type == TypeFloat && (p->t.rows == 4 || p->t.rows == 0)
                         && (p->t.cols == 4 || p->t.cols == 0) && v.size() >= 64, 1))
    {
        if (memcmp(v.data(), m, 64) == 0)
            return;
        memcpy(v.data(), m, 64);
    }
    else
    {
        const uint32_t rows = p->t.rows ? p->t.rows : 4, cols = p->t.cols ? p->t.cols : 4;
        for (uint32_t r = 0; r < rows; ++r)
            for (uint32_t c = 0; c < cols; ++c)
                putFloat(*p, r * cols + c, m[r * 4 + c]);
    }
    fx->shareParam(*p);
}

void fxSetVectorDirect(FxEffect* fx, x86::reg32 handle, const float vec[4])
{
    if (!fx || !handle)
        return;
    FxParam* p = fx->param(handle);
    if (!p)
        return;
    std::vector<uint8_t>& v = p->v();
    if (__builtin_expect(p->t.type == TypeFloat, 1))
    {
        const size_t n = v.size() < 16 ? v.size() : 16;
        if (n)
        {
            if (memcmp(v.data(), vec, n) == 0)
                return;
            memcpy(v.data(), vec, n);
        }
    }
    else
    {
        for (uint32_t i = 0; i < 4; ++i)
            putFloat(*p, i, vec[i]);
    }
    fx->shareParam(*p);
}

void fxSetVectorArrayDirect(FxEffect* fx, x86::reg32 handle, const float* vecs, uint32_t count)
{
    if (!fx || !handle || !vecs || !count)
        return;
    FxParam* p = fx->param(handle);
    if (!p)
        return;
    const uint32_t width = p->t.cols ? p->t.cols : 4;
    std::vector<uint8_t>& dst = p->v();
    if (__builtin_expect(p->t.type == TypeFloat && width == 4, 1))
    {
        const size_t n = std::min<size_t>(size_t(count) * 16, dst.size());
        if (n)
        {
            if (memcmp(dst.data(), vecs, n) == 0)
                return;
            memcpy(dst.data(), vecs, n);
        }
    }
    else
    {
        for (uint32_t v = 0; v < count; ++v)
            for (uint32_t c = 0; c < width; ++c)
                putFloat(*p, v * width + c, vecs[v * 4 + c]);
    }
    fx->shareParam(*p);
}

void fxSetTextureDirect(FxEffect* fx, x86::reg32 handle, x86::reg32 texGuest)
{
    if (!fx || !handle)
        return;
    FxParam* p = fx->param(handle);
    if (!p)
        return;
    Object* o = texGuest ? lookup(texGuest) : nullptr;
    if (texGuest && !o)
        return;
    FxEffect::setTexture(*p, o);
    fx->shareParam(*p);
}

void fxCommitChangesDirect(FxEffect* fx, const x86::CPU& cpu)
{
    if (fx)
        applyPass(*fx, cpu, false);
}

void fxEndPassDirect(FxEffect* fx)
{
    if (!fx)
        return;
    fx->m_pass = 0xffffffff;
    fx->leaveDevice();
    g_fxPassName = nullptr;
}

void fxEndDirect(FxEffect* fx)
{
    if (!fx)
        return;
    fx->m_pass = 0xffffffff;
    fx->leaveDevice();
    g_fxPassName = nullptr;
    fx->m_begun = false;
}

}}
