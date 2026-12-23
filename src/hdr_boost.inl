// HDR highlight expansion on the finished 3D scene, before bloom, CRT, text and menus are added.
// Runs once per 3D camera, on FP16-promoted targets only. Values are gamma-encoded, 1.0 = paper white.
static const char* kHdrBoostHLSL = R"(
Texture2D<float4> srcTex : register(t0);
Texture2D<float4> preTex : register(t1); // the scene before anti-aliasing, valid if g_aa is set
RWTexture2D<float4> dstTex : register(u0);
RWTexture2D<float> coverTex : register(u1);
cbuffer Hdr : register(b0) { float g_boost; float g_start; float g_aa; float g_pad; };
float Peak(float3 c) { return max(c.r, max(c.g, c.b)); }
float Mask(float3 c) { return smoothstep(g_start, 1.0, Peak(c)); }

// How much of the frame is bright, smoothed over time (a scene cut snaps at once)
[numthreads(1, 1, 1)]
void cover() {
    uint w, h;
    srcTex.GetDimensions(w, h);
    float sum = 0.0;
    for (uint y = 0; y < 27; ++y)
        for (uint x = 0; x < 48; ++x)
            sum += Mask(srcTex.Load(int3((x * 2 + 1) * w / 96, (y * 2 + 1) * h / 54, 0)).rgb);
    float now = sum / 1296.0, old = coverTex[uint2(0, 0)];
    coverTex[uint2(0, 0)] = abs(now - old) > 0.12 ? now : lerp(old, now, 0.08);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    dstTex.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    float4 p = srcTex.Load(int3(id.xy, 0));
    if (g_aa > 0.5) {
        // Anti-aliasing spreads lamps that are one pixel thin, which would drop them below the boost range.
        // Bring the local peak back to its level before AA; the soft edge around it keeps its shape.
        float before = 0.0, after = 1e-4;
        for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x) {
                int3 q = int3(clamp(int2(id.xy) + int2(x, y), 0, int2(w, h) - 1), 0);
                before = max(before, Peak(preTex.Load(q).rgb));
                after = max(after, Peak(srcTex.Load(q).rgb));
            }
        float share = saturate(Peak(p.rgb) / after);
        float restore = clamp(before / after, 1.0, 1.6);
        p.rgb *= lerp(1.0, restore, share * share * smoothstep(g_start, 1.0, before));
    }
    // Fade the boost out when much of the frame is bright (snow, white rooms) so it stays near paper white
    float k = lerp(g_boost, 1.0, smoothstep(0.08, 0.40, coverTex[uint2(0, 0)]));
    float t = Mask(p.rgb);
    float gain = 1.0 + (k - 1.0) * t * t;            // linear-light gain
    dstTex[id.xy] = float4(max(p.rgb, 0.0) * pow(gain, 1.0 / 2.2), p.a);
}
)";

// Keeps a copy of the scene as it was before anti-aliasing, for the peak restore above
static void SaveSceneBeforeAA(DeviceState& ds, ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex) {
    HdrBoost& b = ds.hdr;
    b.preScene = nullptr;
    if (b.failed || !g_cfg.hdrTargets || g_cfg.hdrBoost <= 1.0f) return;
    D3D11_TEXTURE2D_DESC d = {}, o = {};
    tex->GetDesc(&d);
    if (d.SampleDesc.Count > 1 || (d.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS && d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)) return;
    if (b.pre) b.pre->GetDesc(&o);
    if (!b.pre || o.Width != d.Width || o.Height != d.Height) {
        b.pre.Reset(); b.preSrv.Reset();
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = d.Width; td.Height = d.Height; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &b.pre)) || FAILED(dev->CreateShaderResourceView(b.pre.Get(), nullptr, &b.preSrv))) {
            b.pre.Reset();
            return;
        }
    }
    ctx->CopySubresourceRegion(b.pre.Get(), 0, 0, 0, 0, tex, 0, nullptr);
    b.preScene = tex;
}

static void RunHdrBoost(DeviceState& ds, ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex) {
    HdrBoost& b = ds.hdr;
    if (b.failed || !g_cfg.hdrTargets || g_cfg.hdrBoost <= 1.0f) return;
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    if (d.SampleDesc.Count > 1 || (d.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS && d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)) return;
    if (!b.cs) {
        ComPtr<ID3DBlob> code, code2, err;
        const float zero = 0.0f;
        D3D11_SUBRESOURCE_DATA zeroInit = { &zero, 4, 4 };
        D3D11_TEXTURE2D_DESC cd = {};
        cd.Width = cd.Height = cd.MipLevels = cd.ArraySize = 1; cd.Format = DXGI_FORMAT_R32_FLOAT;
        cd.SampleDesc.Count = 1; cd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        D3D11_BUFFER_DESC bd = { 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        if (FAILED(D3DCompile(kHdrBoostHLSL, strlen(kHdrBoostHLSL), "HdrBoost", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &err)) ||
            FAILED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &b.cs)) ||
            FAILED(D3DCompile(kHdrBoostHLSL, strlen(kHdrBoostHLSL), "HdrCover", nullptr, nullptr, "cover", "cs_5_0", 0, 0, &code2, &err)) ||
            FAILED(dev->CreateComputeShader(code2->GetBufferPointer(), code2->GetBufferSize(), nullptr, &b.csCover)) ||
            FAILED(dev->CreateTexture2D(&cd, &zeroInit, &b.cover)) || FAILED(dev->CreateUnorderedAccessView(b.cover.Get(), nullptr, &b.coverUav)) ||
            FAILED(dev->CreateBuffer(&bd, nullptr, &b.cb))) {
            LogError("HDR boost init failed: %s", err ? (const char*)err->GetBufferPointer() : "device");
            b.failed = true;
            return;
        }
    }
    if (!b.in || b.w != d.Width || b.h != d.Height) {
        b.in.Reset(); b.out.Reset(); b.srv.Reset(); b.uav.Reset();
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = d.Width; td.Height = d.Height; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_TEXTURE2D_DESC to = td; to.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &b.in)) || FAILED(dev->CreateShaderResourceView(b.in.Get(), nullptr, &b.srv)) ||
            FAILED(dev->CreateTexture2D(&to, nullptr, &b.out)) || FAILED(dev->CreateUnorderedAccessView(b.out.Get(), nullptr, &b.uav))) {
            b.failed = true;
            return;
        }
        b.w = d.Width; b.h = d.Height;
    }
    D3D11StateGuard guard(ctx);
    ID3D11ShaderResourceView* nullPs[8] = {};
    ctx->PSSetShaderResources(0, 8, nullPs);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    float cb[4] = { g_cfg.hdrBoost, g_cfg.hdrBoostStart, b.preScene == tex ? 1.0f : 0.0f, 0 };
    ctx->UpdateSubresource(b.cb.Get(), 0, nullptr, cb, 0, 0);
    ctx->CopySubresourceRegion(b.in.Get(), 0, 0, 0, 0, tex, 0, nullptr);
    ctx->CSSetConstantBuffers(0, 1, b.cb.GetAddressOf());
    ID3D11ShaderResourceView* srvs[2] = { b.srv.Get(), b.preScene == tex ? b.preSrv.Get() : nullptr };
    ctx->CSSetShaderResources(0, 2, srvs);
    ID3D11UnorderedAccessView* uavs[2] = { b.uav.Get(), b.coverUav.Get() };
    ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    ctx->CSSetShader(b.csCover.Get(), nullptr, 0);
    ctx->Dispatch(1, 1, 1);
    ctx->CSSetShader(b.cs.Get(), nullptr, 0);
    ctx->Dispatch((d.Width + 7) / 8, (d.Height + 7) / 8, 1);
    ID3D11UnorderedAccessView* nu[2] = {}; ID3D11ShaderResourceView* ns[2] = {};
    ctx->CSSetUnorderedAccessViews(0, 2, nu, nullptr);
    ctx->CSSetShaderResources(0, 2, ns);
    b.preScene = nullptr;
    ctx->CopySubresourceRegion(tex, 0, 0, 0, 0, b.out.Get(), 0, nullptr);
    if (b.runs++ == 0) LogInfo("HDR boost active on %ux%u scene (x%.1f)", d.Width, d.Height, g_cfg.hdrBoost);
}

// Finds the finished 3D scene: only 3D cameras do a depth pre-pass (no color target), 2D art and UI do not.
static void InspectDrawForHdr(reshade::api::command_list* cmd) {
    if (!g_cfg.hdrTargets || cmd->get_device()->get_api() != reshade::api::device_api::d3d11) return;
    auto* ds = cmd->get_device()->get_private_data<DeviceState>();
    if (!ds) return;
    auto* ctx = reinterpret_cast<ID3D11DeviceContext*>(cmd->get_native());
    ComPtr<ID3D11RenderTargetView> rtv; ComPtr<ID3D11DepthStencilView> dsv; ComPtr<ID3D11Resource> r; ComPtr<ID3D11Texture2D> t;
    ctx->OMGetRenderTargets(1, &rtv, &dsv);
    D3D11_TEXTURE2D_DESC d = {};
    if (dsv) {
        (rtv ? (void)rtv->GetResource(&r) : (void)dsv->GetResource(&r));
        if (!r || FAILED(r.As(&t))) return;
        t->GetDesc(&d);
        if (d.Width < 320 || d.Width == d.Height) return; // shadow maps are square and sit between the pre-pass and the scene
        if (!rtv) { ds->hdrDepthW = d.Width; ds->hdrDepthH = d.Height; }
        else if (ds->hdrDepthW == d.Width && ds->hdrDepthH == d.Height) {
            ds->hdrScene = t.Get();
            ds->hdrDepthW = ds->hdrDepthH = 0;
        }
        return;
    }
    if (!ds->hdrScene) return;
    ID3D11ShaderResourceView* srvs[4] = {};
    ctx->PSGetShaderResources(0, 4, srvs);
    ID3D11Texture2D* hit = nullptr;
    for (auto* s : srvs) if (s) { ComPtr<ID3D11Resource> sr; s->GetResource(&sr); if (sr.Get() == ds->hdrScene) hit = ds->hdrScene; s->Release(); }
    if (!hit) return;
    ds->hdrScene = nullptr;
    RunHdrBoost(*ds, reinterpret_cast<ID3D11Device*>(cmd->get_device()->get_native()), ctx, hit);
}
