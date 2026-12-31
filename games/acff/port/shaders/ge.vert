#version 450
layout(location = 0) in vec4 position;
layout(location = 1) in vec3 uvq;
layout(location = 2) in vec4 color;
layout(location = 3) in vec4 specular;
layout(location = 4) in float fog;
layout(location = 0) out vec3 v_uvq;
layout(location = 1) out vec4 v_color;
layout(location = 2) out vec3 v_specular;
layout(location = 3) out float v_fog;
void main() {
    gl_Position = position;
    v_uvq = uvq;
    v_color = color;
    v_specular = specular.rgb;
    v_fog = fog;
}
