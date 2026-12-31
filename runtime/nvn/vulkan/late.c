// The head correction's game side (LARECOMP_XR_LATE; runtime/xr/xr_late.c is the display's; docs/af/STEREO.md "Head
// correction"): with each set of new pictures the scene's depth, for the next frame draws over it before the refresh the
// picture is moved for, and the set's images handed over to the headset's device.
//
// The depth is kept as 1 / distance along the view, in 1/m, at half the picture's size each way: that is what the move
// needs, it can be read between pixels, and 0 is infinitely far. Of the four depths under a pixel the nearest counts, so
// the edge pixels of a near thing, which carry part of its colour, move with it. Where nothing was drawn (the void, the
// Backdrop) it is the table's floor, as the fade takes it.
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../../platform.h"
#include "../../rt.h"
#include "record.h"
#include "stereo.h"
#include "vk.h"
#ifdef LARECOMP_HAVE_XR
#include "../../xr/xr.h"
#endif

void late_eye_post(const StereoEyePost *e);
void late_begin(VkCommandBuffer cb);
void late_eyes(VkCommandBuffer cb, bool fresh);
void late_end(VkCommandBuffer cb);

#ifndef LARECOMP_HAVE_XR
void late_eye_post(const StereoEyePost *e) { (void)e; }
void late_begin(VkCommandBuffer cb) { (void)cb; }
void late_eyes(VkCommandBuffer cb, bool fresh) { (void)cb, (void)fresh; }
void late_end(VkCommandBuffer cb) { (void)cb; }
#else

extern uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void);

static const char *vs_src =
    "#version 450\n"
    "void main() {\n"
    "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char *fs_src =
    "#version 450\n"
    "layout(push_constant) uniform P {\n"
    "  vec4 ts;  // the eye's fov: tan left, right, up, down\n"
    "  vec4 zt;  // the depth's: A = P[2][2], B = P[2][3], zn, zf - zn\n"
    "  vec4 pl;  // the floor in the eye: its normal, w the offset (n . v = w on it)\n"
    "  vec4 fi;  // the depth's filled part, the size drawn\n"
    "  vec4 m;   // flip, depth in -1..1, metres a game unit, -\n"
    "} u;\n"
    "layout(set = 0, binding = 0) uniform sampler2D dep;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "  vec2 p = gl_FragCoord.xy / u.fi.zw;\n"
    "  vec2 q = vec2(p.x, u.m.x > 0.5 ? 1.0 - p.y : p.y);\n"
    "  vec4 g = textureGather(dep, q * u.fi.xy);\n"
    "  float d = min(min(g.x, g.y), min(g.z, g.w)), w;\n"
    "  if (d < 0.9999) {\n"
    "    float z = (d - u.zt.z) / u.zt.w;\n"
    "    if (u.m.y > 0.5) z = z * 2.0 - 1.0;\n"
    "    w = (z + u.zt.x) / u.zt.y;\n"
    "  } else {\n"
    "    vec3 ray = vec3(mix(u.ts.x, u.ts.y, p.x), mix(u.ts.z, u.ts.w, p.y), -1.0);\n"
    "    w = dot(u.pl.xyz, ray) / u.pl.w;\n"
    "  }\n"
    "  o = vec4(max(w, 0.0) / u.m.z, 0.0, 0.0, 1.0);\n"
    "}\n";
typedef struct { float ts[4], zt[4], pl[4], fi[4], m[4]; } Push;

static struct {
    int ok;  // -1 not tried, 0 failed, 1 ready
    VkDescriptorSetLayout sl;
    VkPipelineLayout pl;
    VkPipeline p;
} g = {.ok = -1};

static bool init(VkFormat fmt) {
    if (g.ok >= 0) return g.ok;
    g.ok = 0;
    VkShaderModule vs = vk_compile_glsl(vs_src, STAGE_VERTEX, "late_depth.vert"), fs = vk_compile_glsl(fs_src, STAGE_FRAGMENT, "late_depth.frag");
    if (!vs || !fs) { LOG("[late] the depth's shaders failed to compile: moved by the head's turn alone\n"); return false; }
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &g.sl));
    VkPushConstantRange pr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &g.sl,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &pc, NULL, &g.pl));
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo bs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = g_vk.vids ? 3u : 2u, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = st,
                                       .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &bs, .pDynamicState = &dy, .layout = g.pl};
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &g.p) != VK_SUCCESS) {
        LOG("[late] the depth's pipeline failed: moved by the head's turn alone\n");
        return false;
    }
    return g.ok = 1;
}

static void image_to(VkCommandBuffer cb, VkImage img, uint32_t base, uint32_t layers, VkImageLayout from, VkImageLayout to, bool give) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = give ? 0 : VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = give ? g_vk.qfam : VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = give ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, base, layers}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    rec_CmdPipelineBarrier2(cb, &di);
}

// (the eye post hook: a new output) its depth, the scene's own at full size when the frame had it, else the game's
// quarter-size copy, each through its own filled part
static struct { bool have; TexBackend *depth; uint32_t layer; float fx, fy, zn, zf; } noted[2];
void late_eye_post(const StereoEyePost *e) {
    if (e->eye < 0 || e->eye > 1) return;
    __typeof__(noted[0]) *n = &noted[e->eye];
    if (e->depth_full) n->depth = e->depth_full, n->layer = e->depth_full_layer, n->fx = e->fax, n->fy = e->fay, n->zn = e->fzn, n->zf = e->fzf;
    else n->depth = e->depth, n->layer = e->depth_layer, n->fx = e->dax, n->fy = e->day, n->zn = e->zn, n->zf = e->zf;
    n->have = n->depth && e->have_matrices;
}

// (device.c vk_frame_end, before the eyes are drawn) the set's image of both eyes: what it held is gone
void late_begin(VkCommandBuffer cb) {
    VkImage eyes, hud;
    if (xr_late_set_images(&eyes, &hud)) image_to(cb, eyes, 0, 2, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false);
}

// (exec.c stereo_eyes, both eyes drawn and the set's views set) the set's depth. fresh: both are new outputs
void late_eyes(VkCommandBuffer cb, bool fresh) {
    if (!xr_late_on()) return;
    float V[2][16], P[2][16], anchor[3], lo[3], hi[3], s = stereo_eye_scale(0);
    bool room, zone;
    XrEyeTarget t[2];
    if (fresh) {
        bool noted_ok = noted[0].have && noted[1].have, table = stereo_table(anchor, &room, &zone, lo, hi);
        bool mat = stereo_eye_matrices(0, V[0], P[0]) && stereo_eye_matrices(1, V[1], P[1]);
        if (!noted_ok || !(s > 0) || !table || !mat) {
            static int said = -1;
            int why = noted_ok | (s > 0) << 1 | table << 2 | mat << 3;
            if (why != said) LOG("[late] pictures without a depth: moved by the head's turn alone (depth %d, scale %g, table %d, matrices %d)\n", noted_ok, s, table, mat);
            said = why;
            xr_late_no_depth();
            return;
        }
    }
    if (!xr_late_depth(fresh, t)) return;
    if (!init(t[0].format)) { xr_late_no_depth(); return; }
    vk_full_barrier(cb);
    image_to(cb, t[0].image, 0, 2, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, false);
    for (int e = 0; e < 2; e++) {
        const float *v = V[e], *p = P[e];
        const __typeof__(noted[0]) *n = &noted[e];
        float w = 2.0f / fabsf(p[0]), c = p[2] / p[0], h = 2.0f / fabsf(p[5]), m = p[6] / p[5];  // (the fov back from the projection: reproj.c fov_tans)
        Push u = {.ts = {c - 0.5f * w, c + 0.5f * w, m + 0.5f * h, m - 0.5f * h},
                  .zt = {p[10], p[11], n->zn, n->zf - n->zn},
                  .pl = {v[1], v[5], v[9], anchor[1] + v[1] * v[3] + v[5] * v[7] + v[9] * v[11]},
                  .fi = {n->fx, n->fy, (float)t[e].extent.width, (float)t[e].extent.height},
                  .m = {renderer_origin_lower_left() ? 1.0f : 0.0f, nvn_depth_mode() == 0 ? 1.0f : 0.0f, s}};
        static const VkComponentMapping id = {0};
        VkDescriptorImageInfo ii = {vk_default_sampler(false), vk_image_view(n->depth, VK_IMAGE_VIEW_TYPE_2D, n->depth->format, 0, 1, n->layer, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT),
                                    VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorSet set = vk_alloc_set(g.sl);
        VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1,
                                   .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
        rec_UpdateDescriptorSets(1, &wr);
        VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = t[e].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRect2D sc = {{0, 0}, t[e].extent};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = sc, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
        rec_CmdBeginRendering(cb, &ri);
        VkViewport vp = {0, 0, (float)sc.extent.width, (float)sc.extent.height, 0, 1};
        rec_CmdSetViewport(cb, 0, 1, &vp);
        rec_CmdSetScissor(cb, 0, 1, &sc);
        if (g_vk.vids) {
            VkVertexInputBindingDescription2EXT vb = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT};
            VkVertexInputAttributeDescription2EXT va = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT};
            rec_CmdSetVertexInputEXT(cb, 0, &vb, 0, &va);
        }
        rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.p);
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pl, 0, 1, &set, 0, NULL);
        rec_CmdPushConstants(cb, g.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof u, &u);
        rec_CmdDraw(cb, 3, 1, 0, 0);
        rec_CmdEndRendering(cb);
    }
    image_to(cb, t[0].image, 0, 2, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, true);
}

// (device.c vk_frame_end, last before the submission) the set's pictures and its HUD go to the headset's device
void late_end(VkCommandBuffer cb) {
    VkImage eyes, hud;
    if (!xr_late_set_images(&eyes, &hud)) return;
    image_to(cb, eyes, 0, 2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true);
    image_to(cb, hud, 0, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, true);
}
#endif
