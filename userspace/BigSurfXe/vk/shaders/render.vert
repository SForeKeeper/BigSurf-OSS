// bsxe-vk render (PLAN §5.8): positions arrive in framebuffer pixels (multiples of 1/4); p / 128 - 1 and the
// viewport transform back to pixels are exact in binary32, so the rasterizer sees the vertices unchanged.
#version 450
layout(location = 0) in vec2 pos_px;
layout(location = 1) in vec4 color;
layout(location = 0) flat out vec4 v_color;
void main()
{
    gl_Position = vec4(pos_px / 128.0 - 1.0, 0.0, 1.0);
    v_color = color;
}
