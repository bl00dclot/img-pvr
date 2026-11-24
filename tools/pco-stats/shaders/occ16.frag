#version 450
layout(push_constant) uniform PC { float pa; float pb; int pr; };
layout(location=0) out vec4 o;
void main() {
  float t0 = fract(gl_FragCoord.x * 0.001100 + gl_FragCoord.y * 0.002100 + pa * 0.0);
  float t1 = fract(gl_FragCoord.x * 0.002200 + gl_FragCoord.y * 0.002800 + pa * 1.0);
  float t2 = fract(gl_FragCoord.x * 0.003300 + gl_FragCoord.y * 0.003500 + pa * 2.0);
  float t3 = fract(gl_FragCoord.x * 0.004400 + gl_FragCoord.y * 0.004200 + pa * 3.0);
  float t4 = fract(gl_FragCoord.x * 0.005500 + gl_FragCoord.y * 0.004900 + pa * 4.0);
  float t5 = fract(gl_FragCoord.x * 0.006600 + gl_FragCoord.y * 0.005600 + pa * 5.0);
  float t6 = fract(gl_FragCoord.x * 0.007700 + gl_FragCoord.y * 0.006300 + pa * 6.0);
  float t7 = fract(gl_FragCoord.x * 0.008800 + gl_FragCoord.y * 0.007000 + pa * 7.0);
  float t8 = fract(gl_FragCoord.x * 0.009900 + gl_FragCoord.y * 0.007700 + pa * 8.0);
  float t9 = fract(gl_FragCoord.x * 0.011000 + gl_FragCoord.y * 0.008400 + pa * 9.0);
  float t10 = fract(gl_FragCoord.x * 0.012100 + gl_FragCoord.y * 0.009100 + pa * 10.0);
  float t11 = fract(gl_FragCoord.x * 0.013200 + gl_FragCoord.y * 0.009800 + pa * 11.0);
  float t12 = fract(gl_FragCoord.x * 0.014300 + gl_FragCoord.y * 0.010500 + pa * 12.0);
  float t13 = fract(gl_FragCoord.x * 0.015400 + gl_FragCoord.y * 0.011200 + pa * 13.0);
  float t14 = fract(gl_FragCoord.x * 0.016500 + gl_FragCoord.y * 0.011900 + pa * 14.0);
  float t15 = fract(gl_FragCoord.x * 0.017600 + gl_FragCoord.y * 0.012600 + pa * 15.0);
  for (int r = 0; r < pr; r++) {
    t0 = fma(t0, pa, t1 * pb);
    t1 = fma(t1, pa, t2 * pb);
    t2 = fma(t2, pa, t3 * pb);
    t3 = fma(t3, pa, t4 * pb);
    t4 = fma(t4, pa, t5 * pb);
    t5 = fma(t5, pa, t6 * pb);
    t6 = fma(t6, pa, t7 * pb);
    t7 = fma(t7, pa, t8 * pb);
    t8 = fma(t8, pa, t9 * pb);
    t9 = fma(t9, pa, t10 * pb);
    t10 = fma(t10, pa, t11 * pb);
    t11 = fma(t11, pa, t12 * pb);
    t12 = fma(t12, pa, t13 * pb);
    t13 = fma(t13, pa, t14 * pb);
    t14 = fma(t14, pa, t15 * pb);
    t15 = fma(t15, pa, t0 * pb);
  }
  float s = t0 + t1 + t2 + t3 + t4 + t5 + t6 + t7 + t8 + t9 + t10 + t11 + t12 + t13 + t14 + t15;
  o = vec4(fract(s), fract(s * 1.7), fract(s * 2.3), 1.0);
}
