// IDXGISwapChain::Present, hooked through the DXGI swapchain vtable (one slot
// swap, no code patched: inline hooks other overlays place on Present - Anubis,
// Steam - stay intact and run after ours), and the D3D11 renderer that draws the
// latest copied ImGui frame into the game's back buffer.
//
// The renderer is the stock Dear ImGui D3D11 backend pipeline (projection
// constant buffer, one vertex/index stream, alpha blend, scissor per draw cmd),
// driven from sa::Frame - a deep copy built on the game thread - instead of a
// live ImDrawData. Full device state is saved before and restored after, so the
// game's own rendering for the frame is untouched.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "sa.h"

#include "../api.h"

#include <d3d11.h>
#include <dxgi.h>
#include <windows.h>

#include <cstring>
#include <string>

namespace sa {
namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
PresentFn g_present_orig = nullptr;
HWND g_hwnd = nullptr;
bool g_dead = false;      // a fatal renderer error: stop drawing, keep passing Present through
bool g_attached = false;  // window_attach + renderer bound to the live device

template <class T> void release(T*& p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

struct Renderer {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11InputLayout* layout = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11Buffer* vb = nullptr;
    ID3D11Buffer* ib = nullptr;
    size_t vb_cap = 0; // in vertices
    size_t ib_cap = 0; // in indices
    ID3D11SamplerState* sampler = nullptr;
    ID3D11RasterizerState* raster = nullptr;
    ID3D11BlendState* blend = nullptr;
    ID3D11DepthStencilState* depth = nullptr;
    ID3D11ShaderResourceView* font = nullptr;

    void reset()
    {
        release(font);
        release(depth);
        release(blend);
        release(raster);
        release(sampler);
        release(ib);
        release(vb);
        vb_cap = ib_cap = 0;
        release(cb);
        release(layout);
        release(ps);
        release(vs);
        release(ctx);
        release(dev);
    }
};
Renderer g_r;

// ImDrawVert: float2 pos, float2 uv, u32 col - 20 bytes. sa_overlay copies these
// bytes verbatim into DrawList::vtx, so the renderer reads them back the same way.
struct Vert {
    float pos[2];
    float uv[2];
    uint32_t col;
};
static_assert(sizeof(Vert) == 20, "ImDrawVert layout");

// Compiled stock ImGui shaders. These are shipped as DXBC blobs so the renderer
// needs no d3dcompiler_47.dll at runtime (the game does not always ship it).
// vs_4_0 / ps_4_0, from the sources below built with fxc /T vs_4_0|ps_4_0 /E main.
//
//   cbuffer vertexBuffer : register(b0) { float4x4 ProjectionMatrix; };
//   struct VS_INPUT { float2 pos:POSITION; float4 col:COLOR0; float2 uv:TEXCOORD0; };
//   struct PS_INPUT { float4 pos:SV_POSITION; float4 col:COLOR0; float2 uv:TEXCOORD0; };
//   PS_INPUT main(VS_INPUT i){ PS_INPUT o; o.pos=mul(ProjectionMatrix,float4(i.pos,0,1));
//                              o.col=i.col; o.uv=i.uv; return o; }
//
//   sampler sampler0; Texture2D texture0;
//   float4 main(PS_INPUT i):SV_Target { return i.col * texture0.Sample(sampler0, i.uv); }
//
// Rather than carry large byte blobs, compile on first use when d3dcompiler is
// present, and fall back to it gracefully. We keep the HLSL here and compile via
// D3DCompile resolved dynamically; if unavailable the overlay stays off but the
// game keeps rendering.
const char kVs[] =
    "cbuffer vertexBuffer : register(b0) { float4x4 ProjectionMatrix; };\n"
    "struct VS_INPUT { float2 pos : POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };\n"
    "struct PS_INPUT { float4 pos : SV_POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };\n"
    "PS_INPUT main(VS_INPUT input) {\n"
    "  PS_INPUT o;\n"
    "  o.pos = mul(ProjectionMatrix, float4(input.pos.xy, 0.f, 1.f));\n"
    "  o.col = input.col;\n"
    "  o.uv = input.uv;\n"
    "  return o;\n"
    "}\n";

const char kPs[] =
    "struct PS_INPUT { float4 pos : SV_POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };\n"
    "sampler sampler0;\n"
    "Texture2D texture0;\n"
    "float4 main(PS_INPUT input) : SV_Target {\n"
    "  return input.col * texture0.Sample(sampler0, input.uv);\n"
    "}\n";

using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT,
                                   UINT, ID3DBlob**, ID3DBlob**);

CompileFn resolve_compile()
{
    const wchar_t* names[] = {L"d3dcompiler_47.dll", L"d3dcompiler_46.dll", L"d3dcompiler_43.dll"};
    for (const wchar_t* n : names) {
        HMODULE dc = GetModuleHandleW(n);
        if (!dc) dc = LoadLibraryW(n);
        if (!dc) continue;
        auto f = reinterpret_cast<CompileFn>(reinterpret_cast<void*>(GetProcAddress(dc, "D3DCompile")));
        if (f) return f;
    }
    return nullptr;
}

bool make_font(ID3D11Device* dev)
{
    const Atlas& a = atlas();
    if (a.w <= 0 || a.h <= 0 || a.pixels.size() < static_cast<size_t>(a.w) * a.h * 4) {
        log("standalone: font atlas empty; overlay off");
        return false;
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = static_cast<UINT>(a.w);
    td.Height = static_cast<UINT>(a.h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sr = {};
    sr.pSysMem = a.pixels.data();
    sr.SysMemPitch = static_cast<UINT>(a.w) * 4;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, &sr, &tex)) || !tex) {
        log("standalone: font texture create failed; overlay off");
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
    svd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    svd.Texture2D.MipLevels = 1;
    HRESULT hr = dev->CreateShaderResourceView(tex, &svd, &g_r.font);
    tex->Release();
    if (FAILED(hr) || !g_r.font) {
        log("standalone: font SRV create failed; overlay off");
        return false;
    }
    return true;
}

bool create(ID3D11Device* dev)
{
    g_r.reset();
    g_r.dev = dev;
    dev->AddRef();
    dev->GetImmediateContext(&g_r.ctx);

    CompileFn compile = resolve_compile();
    if (!compile) {
        log("standalone: D3DCompile unavailable; overlay off");
        return false;
    }
    ID3DBlob* vsb = nullptr;
    ID3DBlob* psb = nullptr;
    if (FAILED(compile(kVs, sizeof kVs - 1, nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, nullptr)) ||
        FAILED(compile(kPs, sizeof kPs - 1, nullptr, nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, nullptr))) {
        release(vsb);
        release(psb);
        log("standalone: shader compile failed; overlay off");
        return false;
    }
    bool ok = SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_r.vs)) &&
              SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_r.ps));
    if (ok) {
        const D3D11_INPUT_ELEMENT_DESC il[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Vert, pos), D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Vert, uv), D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, offsetof(Vert, col), D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        ok = SUCCEEDED(dev->CreateInputLayout(il, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &g_r.layout));
    }
    release(vsb);
    release(psb);
    if (!ok) {
        log("standalone: shader object create failed; overlay off");
        return false;
    }

    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = sizeof(float) * 16;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&cbd, nullptr, &g_r.cb))) {
        log("standalone: constant buffer create failed; overlay off");
        return false;
    }

    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    dev->CreateBlendState(&bd, &g_r.blend);

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.ScissorEnable = TRUE;
    rd.DepthClipEnable = TRUE;
    dev->CreateRasterizerState(&rd, &g_r.raster);

    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable = FALSE;
    dsd.StencilEnable = FALSE;
    dev->CreateDepthStencilState(&dsd, &g_r.depth);

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
    dev->CreateSamplerState(&sd, &g_r.sampler);

    if (!g_r.blend || !g_r.raster || !g_r.depth || !g_r.sampler) {
        log("standalone: render state create failed; overlay off");
        return false;
    }
    if (!make_font(dev)) return false;
    return true;
}

bool grow_buffers(size_t vtx, size_t idx)
{
    if (vtx > g_r.vb_cap || !g_r.vb) {
        release(g_r.vb);
        g_r.vb_cap = vtx + 5000;
        D3D11_BUFFER_DESC d = {};
        d.ByteWidth = static_cast<UINT>(g_r.vb_cap * sizeof(Vert));
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_r.dev->CreateBuffer(&d, nullptr, &g_r.vb))) {
            g_r.vb_cap = 0;
            return false;
        }
    }
    if (idx > g_r.ib_cap || !g_r.ib) {
        release(g_r.ib);
        g_r.ib_cap = idx + 10000;
        D3D11_BUFFER_DESC d = {};
        d.ByteWidth = static_cast<UINT>(g_r.ib_cap * sizeof(uint16_t));
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_INDEX_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_r.dev->CreateBuffer(&d, nullptr, &g_r.ib))) {
            g_r.ib_cap = 0;
            return false;
        }
    }
    return true;
}

// Saved device state, restored after our draw so the game sees nothing changed.
struct State {
    UINT scissor_n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT vp_n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    ID3D11RasterizerState* raster = nullptr;
    ID3D11BlendState* blend = nullptr;
    FLOAT blend_factor[4];
    UINT sample_mask = 0;
    ID3D11DepthStencilState* depth = nullptr;
    UINT stencil_ref = 0;
    ID3D11ShaderResourceView* ps_srv = nullptr;
    ID3D11SamplerState* ps_sampler = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11Buffer* vs_cb = nullptr;
    UINT ps_inst_n = 256;
    ID3D11ClassInstance* ps_inst[256] = {};
    UINT vs_inst_n = 256;
    ID3D11ClassInstance* vs_inst[256] = {};
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ib_fmt = DXGI_FORMAT_UNKNOWN;
    UINT ib_off = 0;
    ID3D11Buffer* vb = nullptr;
    UINT vb_stride = 0;
    UINT vb_off = 0;
    ID3D11InputLayout* layout = nullptr;

    void save(ID3D11DeviceContext* c)
    {
        c->RSGetScissorRects(&scissor_n, scissors);
        c->RSGetViewports(&vp_n, vps);
        c->RSGetState(&raster);
        c->OMGetBlendState(&blend, blend_factor, &sample_mask);
        c->OMGetDepthStencilState(&depth, &stencil_ref);
        c->PSGetShaderResources(0, 1, &ps_srv);
        c->PSGetSamplers(0, 1, &ps_sampler);
        c->PSGetShader(&ps, ps_inst, &ps_inst_n);
        c->VSGetShader(&vs, vs_inst, &vs_inst_n);
        c->VSGetConstantBuffers(0, 1, &vs_cb);
        c->IAGetPrimitiveTopology(&topology);
        c->IAGetIndexBuffer(&ib, &ib_fmt, &ib_off);
        c->IAGetVertexBuffers(0, 1, &vb, &vb_stride, &vb_off);
        c->IAGetInputLayout(&layout);
    }
    void restore(ID3D11DeviceContext* c)
    {
        c->RSSetScissorRects(scissor_n, scissors);
        c->RSSetViewports(vp_n, vps);
        c->RSSetState(raster);
        release(raster);
        c->OMSetBlendState(blend, blend_factor, sample_mask);
        release(blend);
        c->OMSetDepthStencilState(depth, stencil_ref);
        release(depth);
        c->PSSetShaderResources(0, 1, &ps_srv);
        release(ps_srv);
        c->PSSetSamplers(0, 1, &ps_sampler);
        release(ps_sampler);
        c->PSSetShader(ps, ps_inst, ps_inst_n);
        release(ps);
        for (UINT i = 0; i < ps_inst_n; ++i) release(ps_inst[i]);
        c->VSSetShader(vs, vs_inst, vs_inst_n);
        release(vs);
        for (UINT i = 0; i < vs_inst_n; ++i) release(vs_inst[i]);
        c->VSSetConstantBuffers(0, 1, &vs_cb);
        release(vs_cb);
        c->IASetPrimitiveTopology(topology);
        c->IASetIndexBuffer(ib, ib_fmt, ib_off);
        release(ib);
        c->IASetVertexBuffers(0, 1, &vb, &vb_stride, &vb_off);
        release(vb);
        c->IASetInputLayout(layout);
        release(layout);
    }
};

void set_projection(const Frame& f)
{
    float l = f.display_pos[0];
    float t = f.display_pos[1];
    float r = l + f.display_size[0];
    float b = t + f.display_size[1];
    const float mvp[16] = {
        2.f / (r - l), 0.f, 0.f, 0.f,
        0.f, 2.f / (t - b), 0.f, 0.f,
        0.f, 0.f, 0.5f, 0.f,
        (r + l) / (l - r), (t + b) / (b - t), 0.5f, 1.f,
    };
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_r.ctx->Map(g_r.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, mvp, sizeof mvp);
        g_r.ctx->Unmap(g_r.cb, 0);
    }
}

void draw(const Frame& f)
{
    if (f.total_vtx == 0 || f.total_idx == 0) return;
    if (!grow_buffers(f.total_vtx, f.total_idx)) return;

    ID3D11DeviceContext* c = g_r.ctx;
    D3D11_MAPPED_SUBRESOURCE mv, mi;
    if (FAILED(c->Map(g_r.vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mv))) return;
    if (FAILED(c->Map(g_r.ib, 0, D3D11_MAP_WRITE_DISCARD, 0, &mi))) {
        c->Unmap(g_r.vb, 0);
        return;
    }
    auto* vd = static_cast<uint8_t*>(mv.pData);
    auto* id = static_cast<uint16_t*>(mi.pData);
    for (const DrawList& dl : f.lists) {
        std::memcpy(vd, dl.vtx.data(), dl.vtx.size());
        vd += dl.vtx.size();
        std::memcpy(id, dl.idx.data(), dl.idx.size() * sizeof(uint16_t));
        id += dl.idx.size();
    }
    c->Unmap(g_r.ib, 0);
    c->Unmap(g_r.vb, 0);

    set_projection(f);

    D3D11_VIEWPORT vp = {};
    vp.Width = f.display_size[0];
    vp.Height = f.display_size[1];
    vp.MinDepth = 0.f;
    vp.MaxDepth = 1.f;
    c->RSSetViewports(1, &vp);

    UINT stride = sizeof(Vert);
    UINT offset = 0;
    c->IASetInputLayout(g_r.layout);
    c->IASetVertexBuffers(0, 1, &g_r.vb, &stride, &offset);
    c->IASetIndexBuffer(g_r.ib, DXGI_FORMAT_R16_UINT, 0);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(g_r.vs, nullptr, 0);
    c->VSSetConstantBuffers(0, 1, &g_r.cb);
    c->PSSetShader(g_r.ps, nullptr, 0);
    c->PSSetSamplers(0, 1, &g_r.sampler);
    const float blend_factor[4] = {0.f, 0.f, 0.f, 0.f};
    c->OMSetBlendState(g_r.blend, blend_factor, 0xffffffff);
    c->OMSetDepthStencilState(g_r.depth, 0);
    c->RSSetState(g_r.raster);

    int global_vtx = 0;
    unsigned global_idx = 0;
    float clip_off_x = f.display_pos[0];
    float clip_off_y = f.display_pos[1];
    for (const DrawList& dl : f.lists) {
        for (const DrawCmd& cmd : dl.cmds) {
            if (cmd.elem_count == 0) continue;
            D3D11_RECT clip;
            clip.left = static_cast<LONG>(cmd.clip[0] - clip_off_x);
            clip.top = static_cast<LONG>(cmd.clip[1] - clip_off_y);
            clip.right = static_cast<LONG>(cmd.clip[2] - clip_off_x);
            clip.bottom = static_cast<LONG>(cmd.clip[3] - clip_off_y);
            if (clip.right <= clip.left || clip.bottom <= clip.top) continue;
            c->RSSetScissorRects(1, &clip);
            c->PSSetShaderResources(0, 1, &g_r.font); // single atlas: id 1 == font
            c->DrawIndexed(cmd.elem_count, cmd.idx_offset + global_idx, cmd.vtx_offset + global_vtx);
        }
        global_idx += static_cast<unsigned>(dl.idx.size());
        global_vtx += static_cast<int>(dl.vtx.size() / sizeof(Vert));
    }
}

// The guarded body: all the C++ objects (shared_ptr, string) live here, so the
// __try wrapper below stays free of object unwinding (avoids C2712).
void render_present(IDXGISwapChain* sc)
{
    if (!g_attached) {
        ID3D11Device* dev = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) && dev) {
            DXGI_SWAP_CHAIN_DESC desc = {};
            sc->GetDesc(&desc);
            HWND hwnd = desc.OutputWindow ? desc.OutputWindow : g_hwnd;
            std::string why;
            if (hwnd && window_attach(hwnd, &why) && create(dev)) {
                g_hwnd = hwnd;
                g_attached = true;
                log("standalone: overlay renderer attached (%ux%u)", desc.BufferDesc.Width, desc.BufferDesc.Height);
            } else {
                g_dead = true;
                log("standalone: overlay attach failed (%s); overlay off", why.empty() ? "renderer" : why.c_str());
            }
            dev->Release();
        }
    }

    if (g_attached) {
        DXGI_SWAP_CHAIN_DESC desc = {};
        sc->GetDesc(&desc);
        set_backbuffer_size(desc.BufferDesc.Width, desc.BufferDesc.Height);

        std::shared_ptr<const Frame> frame = frame_take();
        if (frame && !frame->lists.empty()) {
            ID3D11RenderTargetView* rtv = nullptr;
            ID3D11Texture2D* bb = nullptr;
            if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) && bb) {
                if (SUCCEEDED(g_r.dev->CreateRenderTargetView(bb, nullptr, &rtv)) && rtv) {
                    State st;
                    st.save(g_r.ctx);
                    g_r.ctx->OMSetRenderTargets(1, &rtv, nullptr);
                    draw(*frame);
                    st.restore(g_r.ctx);
                    rtv->Release();
                }
                bb->Release();
            }
        }
    }
}

void guarded_render(IDXGISwapChain* sc, bool* faulted)
{
    *faulted = false;
    __try {
        render_present(sc);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *faulted = true;
    }
}

HRESULT STDMETHODCALLTYPE hk_present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    if (!g_dead) {
        bool faulted = false;
        guarded_render(sc, &faulted);
        if (faulted) {
            g_dead = true;
            log("standalone: exception in Present renderer; overlay off");
        }
    }
    return g_present_orig(sc, sync, flags);
}

// A throwaway device + swapchain to read the IDXGISwapChain vtable, so Present's
// slot can be swapped without touching the game's own swapchain object.
bool read_present_slot(HWND hwnd, void*** out_vtbl, std::string* why)
{
    DXGI_SWAP_CHAIN_DESC scd = {};
    scd.BufferCount = 1;
    scd.BufferDesc.Width = 16;
    scd.BufferDesc.Height = 16;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferDesc.RefreshRate.Numerator = 60;
    scd.BufferDesc.RefreshRate.Denominator = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* sc = nullptr;
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, want,
                                               ARRAYSIZE(want), D3D11_SDK_VERSION, &scd, &sc, &dev, &got, &ctx);
    if (FAILED(hr) || !sc) {
        if (why) *why = "D3D11CreateDeviceAndSwapChain failed";
        return false;
    }
    *out_vtbl = *reinterpret_cast<void***>(sc);
    release(sc);
    release(ctx);
    release(dev);
    return true;
}

} // namespace

bool present_hook_install(void* hwnd, std::string* why)
{
    if (g_present_orig) return true; // already installed
    g_hwnd = static_cast<HWND>(hwnd);

    void** vtbl = nullptr;
    if (!read_present_slot(g_hwnd, &vtbl, why)) return false;
    if (!vtbl) {
        if (why) *why = "null swapchain vtable";
        return false;
    }

    void** slot = &vtbl[8]; // IDXGISwapChain::Present
    g_present_orig = reinterpret_cast<PresentFn>(*slot);

    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
        g_present_orig = nullptr;
        if (why) *why = "VirtualProtect on Present slot failed";
        return false;
    }
    *slot = reinterpret_cast<void*>(&hk_present);
    VirtualProtect(slot, sizeof(void*), old, &old);

    log("standalone: Present hooked (vtable slot 8)");
    return true;
}

} // namespace sa
