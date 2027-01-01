#version 450
// The picture streamed from a PC with SteamVR's menus on top of it, through the lens correction.
// SteamVR has a shader for the stream alone and one for menus over an ordinary picture.  With both there it uses the second, and the stream is pink.
// This one does both.  q2chroma.py puts it in place of a shader that is never used here.
// Build: glslangValidator -V --target-env vulkan1.0 -e PS_DISTORT --source-entrypoint main q2stream.frag -o q2stream.spv
//
// The stream holds a wide picture and, next to it, a sharp one of its middle.  "place" says where (each a column of the matrix):
//   0  the part of the wide picture that the sharp one covers      1  the wide picture
//   3  x: switches in the upper 16 bits (2 = no sharp picture, 4 = YCgCo colours, otherwise BT.709)      zw: start of the sharp picture
layout(set=0, binding=9) uniform texture2D picture[3];
layout(set=0, binding=13) uniform texture2D menus;
layout(set=0, binding=25) uniform sampler smp;
layout(set=0, binding=4, std140) uniform Draw { layout(offset=160) vec4 brightness; layout(offset=256) uint side; } draw;
struct Side { mat4 other[6]; mat4 place; };
struct Frame { uvec4 other[2]; Side side[2]; };
layout(set=0, binding=6, std140, row_major) uniform Frames { uint now; Frame frame[3]; } frames;
layout(location=0) noperspective in vec4 red;      // xy: place in the picture, zw: place in the menus
layout(location=1) noperspective in vec4 green;
layout(location=2) noperspective in vec4 blue;
layout(location=3) flat in uint which;
layout(location=0) out vec4 result;

vec3 rgb(vec4 v, uint switches)
{
	if ((switches & 4u) != 0u) {
		float y = v.y, co = v.x * 2.0 - 1.0, cg = v.z * 2.0 - 1.0;
		return vec3(y + co - cg, y + cg, y - co - cg);
	}
	vec3 c = vec3(v.y, v.z - 0.501960814, v.x - 0.501960814);
	return vec3(c.x + 1.57480001 * c.z, c.x - 0.187299997 * c.y - 0.468100011 * c.z, c.x + 1.8556 * c.y);
}

// 1 inside, going down to 0 near the edge
float inside(vec2 at, float from, float slope)
{
	vec2 d = abs(at * 2.0 - 1.0);
	return 1.0 - clamp((max(d.x, d.y) - from) * slope, 0.0, 1.0);
}

vec3 colour(vec4 at, mat4 p, uint switches)
{
	vec4 sharp = p[0], wide = p[1];
	vec2 in_sharp = (at.xy - sharp.xy) / (sharp.zw - sharp.xy);
	float s = (switches & 2u) != 0u ? 0.0 : inside(in_sharp, 0.8, 5.26315784);
	vec3 v = rgb(textureLod(sampler2D(picture[which], smp), at.xy, 0.0), switches);
	if (s > 0.0)
		v = mix(v, rgb(textureLod(sampler2D(picture[which], smp), p[3].zw + in_sharp * (wide.zw - wide.xy), 0.0), switches), s);
	v *= inside((at.xy - wide.xy) / (wide.zw - wide.xy), 0.95, 24.9999866);
	vec4 m = texture(sampler2D(menus, smp), at.zw);
	return m.rgb + v * (1.0 - m.a);
}

void main()
{
	mat4 p = frames.frame[which].side[draw.side == 0u ? 0 : 1].place;
	uint switches = floatBitsToUint(p[3].x) >> 16;
	// each colour has its own place, which takes out the lens' coloured edges
	result = vec4(vec3(colour(red, p, switches).r, colour(green, p, switches).g, colour(blue, p, switches).b) * draw.brightness.rgb, 1.0);
}
