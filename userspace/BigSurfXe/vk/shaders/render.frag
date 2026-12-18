// bsxe-vk render (PLAN §5.8): flat colour, channels exactly 0.0 or 1.0, so UNORM8 stores 0 or 255.
#version 450
layout(location = 0) flat in vec4 v_color;
layout(location = 0) out vec4 o_color;
void main()
{
    o_color = v_color;
}
