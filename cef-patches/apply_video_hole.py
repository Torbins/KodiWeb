#!/usr/bin/env python3
"""Let video hole quads punch a transparent hole in non-Cast builds (idempotent).

Without a Cast overlay processor, SkiaRenderer draws VideoHoleDrawQuad as an
opaque black quad (OverlayCandidate::RequiresOverlay() fallback in
DrawQuadInternal) or as an "unsupported" quad. With KODI_VIDEO_HOLE set
(inherited by the GPU process) the quad clears its area to transparent
instead, so Kodi's video shows through the OSR frame below the page content.

A hole only clears its own render pass. Content in a separate render pass (an
iframe with rounded corners or clipping, a player layer with effects) is then
blended over its parent, whose content below still covers the video. So each
render pass's hole rects, including those of the passes it draws, are cleared
in the parent too, just before the render pass is drawn into it.

Usage: apply_video_hole.py <chromium/src>
"""
import pathlib
import sys

SRC = pathlib.Path(sys.argv[1])
p = SRC / "components/viz/service/display/skia_renderer.cc"
s = p.read_text()
if "KodiReportVideoGeometry(this," in s:
    # Geometry extends two of the hole patch's replacement blocks.
    print("skip (already patched): video holes and geometry")
    sys.exit(0)


def patch(name, old, new):
    global s
    if new in s:
        print(f"skip (already patched): {name}")
        return
    if s.count(old) != 1:
        sys.exit(f"anchor not found in skia_renderer.cc: {name}")
    s = s.replace(old, new)
    print(f"patched: {name}")


patch("helper", """namespace viz {
""", """namespace viz {

namespace {
// Kodi embedding: video hole quads become transparent holes in the output.
bool KodiVideoHoleEnabled() {
  static const bool enabled = [] {
    const char* env = getenv("KODI_VIDEO_HOLE");
    return env && *env && env[0] != '0';
  }();
  return enabled;
}
}  // namespace
""")

patch("requires-overlay fallback", """  if (OverlayCandidate::RequiresOverlay(quad)) {
    // We cannot composite this quad properly, replace it with a fallback""",
      """  if (OverlayCandidate::RequiresOverlay(quad) &&
      !(quad->material == DrawQuad::Material::kVideoHole &&
        KodiVideoHoleEnabled())) {
    // We cannot composite this quad properly, replace it with a fallback""")

patch("video hole case", """    case DrawQuad::Material::kVideoHole:
      // VideoHoleDrawQuad should only be used by Cast, and should
      // have been replaced by cast-specific OverlayProcessor before
      // reach here. In non-cast build, an untrusted render could send such
      // Quad and the quad would then reach here unexpectedly. Therefore
      // we should skip NOTREACHED() so an untrusted render is not capable
      // of causing a crash.
      DrawUnsupportedQuad(quad, rpdq_params, params);
      break;""", """    case DrawQuad::Material::kVideoHole:
      // VideoHoleDrawQuad should only be used by Cast, and should
      // have been replaced by cast-specific OverlayProcessor before
      // reach here. In non-cast build, an untrusted render could send such
      // Quad and the quad would then reach here unexpectedly. Therefore
      // we should skip NOTREACHED() so an untrusted render is not capable
      // of causing a crash.
      // Kodi embedding (KODI_VIDEO_HOLE): clear the area, the embedder
      // composites the video below the transparent frame.
      if (KodiVideoHoleEnabled()) {
        params->blend_mode = SkBlendMode::kClear;
        DrawColoredQuad(SkColors::kTransparent, rpdq_params, params);
      } else {
        DrawUnsupportedQuad(quad, rpdq_params, params);
      }
      break;""")

patch("propagate: compute holes per render pass", """  DCHECK(!current_gpu_commands_completed_fence_->was_set());
  DCHECK(!current_release_fence_->was_set());
}""", """  DCHECK(!current_gpu_commands_completed_fence_->was_set());
  DCHECK(!current_release_fence_->was_set());

  // Kodi embedding: video hole rects of each render pass in its own space,
  // with those of the render passes it draws (children come first).
  kodi_video_holes_.clear();
  if (KodiVideoHoleEnabled() && current_frame()->render_passes_in_draw_order) {
    for (const auto& pass : *current_frame()->render_passes_in_draw_order) {
      std::vector<gfx::RectF> holes;
      for (const DrawQuad* quad : pass->quad_list) {
        std::vector<gfx::RectF> local;
        if (quad->material == DrawQuad::Material::kVideoHole) {
          local.emplace_back(quad->visible_rect);
        } else if (quad->material ==
                   DrawQuad::Material::kAggregatedRenderPass) {
          auto it = kodi_video_holes_.find(
              AggregatedRenderPassDrawQuad::MaterialCast(quad)->render_pass_id);
          if (it != kodi_video_holes_.end()) {
            local = it->second;
          }
        }
        const SharedQuadState* sqs = quad->shared_quad_state;
        for (gfx::RectF r : local) {
          r = sqs->quad_to_target_transform.MapRect(r);
          if (sqs->clip_rect) {
            r.Intersect(gfx::RectF(*sqs->clip_rect));
          }
          if (!r.IsEmpty()) {
            holes.push_back(r);
          }
        }
      }
      if (!holes.empty()) {
        kodi_video_holes_[pass->id] = std::move(holes);
      }
    }
  }
}

// Kodi embedding: clear the video holes of |quad|'s render pass in the
// current target before the render pass is drawn over it.
void SkiaRenderer::ClearKodiVideoHoles(const AggregatedRenderPassDrawQuad* quad,
                                       const DrawRPDQParams* rpdq_params,
                                       DrawQuadParams* params) {
  // A bypassed outer render pass has already cleared these (its holes
  // include those of the render passes it draws).
  if (rpdq_params) {
    return;
  }
  auto it = kodi_video_holes_.find(quad->render_pass_id);
  if (it == kodi_video_holes_.end()) {
    return;
  }
  if (!batched_quads_.empty()) {
    FlushBatchedQuads();
  }
  SkAutoCanvasRestore acr(current_canvas_, true /* do_save */);
  PrepareCanvas(params->scissor_rect, params->mask_filter_info,
                &params->content_device_transform);
  SkPaint paint;
  paint.setBlendMode(SkBlendMode::kClear);
  for (gfx::RectF r : it->second) {
    r.Intersect(params->visible_rect);
    if (!r.IsEmpty()) {
      current_canvas_->drawRect(gfx::RectFToSkRect(r), paint);
    }
  }
}""")

patch("propagate: clear before drawing a render pass", """    case DrawQuad::Material::kAggregatedRenderPass:
      DrawRenderPassQuad(""", """    case DrawQuad::Material::kAggregatedRenderPass:
      ClearKodiVideoHoles(AggregatedRenderPassDrawQuad::MaterialCast(quad),
                          rpdq_params, params);
      DrawRenderPassQuad(""")

inc = '#include "components/viz/service/display/skia_renderer.h"\n'
if "#include <stdlib.h>" not in s:
    s = s.replace(inc, inc + "\n#include <stdlib.h>\n", 1)
p.write_text(s)

# Header: the hole map and the clear helper.
h = SRC / "components/viz/service/display/skia_renderer.h"
t = h.read_text()
if "kodi_video_holes_" in t:
    print("skip (already patched): header")
else:
    old = """  void DrawRenderPassQuad(const AggregatedRenderPassDrawQuad* quad,
                          const DrawRPDQParams* bypassed_rpdq_params,
                          DrawQuadParams* params);
"""
    if t.count(old) != 1:
        sys.exit("anchor not found in skia_renderer.h")
    t = t.replace(old, old + """
  // Kodi embedding (KODI_VIDEO_HOLE): video hole rects of each render pass in
  // its own space, cleared in the parent target before the pass is drawn.
  void ClearKodiVideoHoles(const AggregatedRenderPassDrawQuad* quad,
                           const DrawRPDQParams* rpdq_params,
                           DrawQuadParams* params);
  base::flat_map<AggregatedRenderPassId, std::vector<gfx::RectF>>
      kodi_video_holes_;
""")
    h.write_text(t)
    print("patched: header")
