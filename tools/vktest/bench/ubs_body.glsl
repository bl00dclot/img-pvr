// SPDX-License-Identifier: MIT
// XCLIPSE: ubrest: shared body of ubs1..ubs8.frag: a texture read, 10 uniform ifs on push-constant flags, each with a
// dependent chain of UBS_N multiply-adds on one float (body of about UBS_N instructions), as the game's lean fs has.
layout(push_constant, std140) uniform P { vec4 v[5]; ivec4 m[3]; };
layout(set = 0, binding = 0) uniform sampler2D t;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 o;
#define STEP(k, f, s) if (m[f / 4][f % 4] != 0) { for (int i = 0; i < UBS_N; i++) x = x * v[(k + i) % 5][(k + 3 * i) % 4] + v[(k + 2 * i + 1) % 5][s]; }
void main()
{
   vec4 c = texture(t, uv);
   float x = c.r;
   STEP(0, 0, 0) STEP(1, 1, 1) STEP(2, 2, 2) STEP(3, 3, 3) STEP(4, 4, 0)
   STEP(0, 5, 1) STEP(1, 6, 2) STEP(2, 7, 3) STEP(3, 8, 0) STEP(4, 9, 1)
   o = vec4(clamp(c.rgb + vec3(x), 0.0, 1.0), c.a);
}
