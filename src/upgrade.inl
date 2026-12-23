// HDR path: SIGNALIS renders its scene and post chain in 8-bit and composites into R16G16B16A16_UNORM, so
// everything is clipped at SDR white. Promote those render targets to FP16.
static std::set<uint64_t> g_upRes; static std::mutex g_upMtx; static thread_local bool tl_up = false;
static bool U_Create(reshade::api::device* dev, reshade::api::resource_desc& d, reshade::api::subresource_data* init, reshade::api::resource_usage) {
    using namespace reshade::api; tl_up = false;
    if (!g_cfg.hdrTargets || dev->get_api() != device_api::d3d11 || d.type != resource_type::texture_2d || init) return false;
    if ((d.usage & resource_usage::render_target) == 0 || d.texture.samples > 1 || d.texture.width < 160 || d.texture.height < 90) return false;
    switch (d.texture.format) {
    case format::r8g8b8a8_typeless: case format::r8g8b8a8_unorm: case format::r16g16b16a16_typeless: case format::r16g16b16a16_unorm: break;
    default: return false; }
    d.texture.format = format::r16g16b16a16_typeless; tl_up = true; return true;
}
static void U_Init(reshade::api::device*, const reshade::api::resource_desc& d, const reshade::api::subresource_data*, reshade::api::resource_usage, reshade::api::resource r) {
    std::lock_guard<std::mutex> l(g_upMtx); if (tl_up && d.type == reshade::api::resource_type::texture_2d) g_upRes.insert(r.handle); else g_upRes.erase(r.handle); tl_up = false;
}
static void U_Destroy(reshade::api::device*, reshade::api::resource r) { std::lock_guard<std::mutex> l(g_upMtx); g_upRes.erase(r.handle); }
static bool U_View(reshade::api::device*, reshade::api::resource r, reshade::api::resource_usage, reshade::api::resource_view_desc& d) {
    using namespace reshade::api; { std::lock_guard<std::mutex> l(g_upMtx); if (!g_upRes.count(r.handle)) return false; }
    if (d.format == format::r16g16b16a16_float) return false; d.format = format::r16g16b16a16_float; return true;
}
