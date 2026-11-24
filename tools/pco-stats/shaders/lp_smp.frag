#version 450
layout(set=0, binding=0) uniform sampler2D tex;
layout(push_constant) uniform PC { int n; int m; float k; };
layout(location=0) in vec2 uv;
layout(location=0) out vec4 o;
void main() {
  vec4 acc = vec4(0.0);
  for (int i = 0; i < n; i++) {
    vec4 c = texture(tex, uv + vec2(float(i) * 0.01, k));
    if (i == m) break;
    acc += c;
  }
  o = acc;
}
