/*
XGPU_POST.C

The post-process passes of display.anti_aliasing (xgpu.h): FXAA and SMAA,
run on a render target in place, over the rectangle of a window's 3D view.
Each pass draws one triangle covering the rectangle (its corners from
gl_VertexID, with no vertex data) and finds its texels from gl_FragCoord: a
target's rows are the picture's from the top, as the passes' own textures'
are, so no coordinate is turned over. The target's pixels are copied first,
so that no pass reads what it writes, and only colour is written back: the
game keeps values of its own in destination alpha. The programs are built
when the setting is chosen (xgpu_post_prepare), not in the middle of a frame.

FXAA is written here, after Timothy Lottes' description: the direction of an
edge from the luma around a pixel, the edge's ends found by stepping along
it, and the pixel blended across it by where it lies between them, or by how
much it stands out from its neighbours. SMAA is port/third_party/smaa's,
compiled as GLSL at its HIGH preset: edges from luma, blending weights from
its lookup textures, then the blend. Android has FXAA only (d3d8_gl.c's
anti_aliasing_values).

display.hdr's passes are here too (xgpu_tone_map.h): the tone mapping of a
window's 3D view in the GL_RGBA16F back buffer, in place as the
anti-aliasing is (and before it), and the presentation of that back buffer
into the window, which a blit from a floating-point target would not make
linear for an HDR display. The game's values are gamma encoded (the Xbox
sent them to the television as they were): the tone mapping takes them to
linear light (a power of 2.2), scales them by the exposure, brings what is
past white into the display's range with its curve, and encodes them
again. The OpenGL path and the curves are hkmodd's (OpenCE pull request
280, before its license changed).
*/

#include "xgpu.h"
#include "xgpu_tone_map.h"

#include <stdlib.h>

#ifndef HALO_GL_ES
#include "zlib_prefixed.h"

/* port/third_party/smaa, embedded by tools/embed_assets.py: the shader's
text (ending in a NUL), and the lookup textures' bytes compressed with
zlib; each size 0 where the build had no such file */
extern const unsigned int xgpu_smaa_shader[];
extern const unsigned long xgpu_smaa_shader_size;
extern const unsigned int xgpu_smaa_area_texture[];
extern const unsigned long xgpu_smaa_area_texture_size;
extern const unsigned int xgpu_smaa_search_texture[];
extern const unsigned long xgpu_smaa_search_texture_size;
#endif

enum
{
	_post_program_fxaa,
	_post_program_smaa_edges,
	_post_program_smaa_weights,
	_post_program_smaa_blend,
	_post_program_tone_map,
	_post_program_present,
	NUMBER_OF_POST_PROGRAMS
};

/* the sets of programs that build or fail together (post.failed) */
enum
{
	_post_set_fxaa,
	_post_set_smaa,
	_post_set_hdr,
	NUMBER_OF_POST_SETS
};

static struct
{
	GLuint vertex_shader;
	GLuint programs[NUMBER_OF_POST_PROGRAMS];
	/* each program's metrics uniform, FXAA's bounds, the tone mapping's
	settings, and the presentation's rectangle and encoding */
	GLint metrics[NUMBER_OF_POST_PROGRAMS];
	GLint bounds;
	GLint tone, rectangle, encoding;
	/* each set's programs or textures could not be made */
	BOOL failed[NUMBER_OF_POST_SETS];
	/* the size of the textures below, and color's internal format */
	unsigned long width, height;
	GLenum color_format;
	/* the target's pixels before the pass, and SMAA's edges and blending
	weights */
	GLuint color, edges, weights;
	GLuint color_framebuffer, edges_framebuffer, weights_framebuffer;
	/* SMAA's lookup textures */
	GLuint area, search;
	/* linear and clamped, as FXAA and SMAA sample */
	GLuint sampler;
	/* no attributes: the triangle comes from gl_VertexID */
	GLuint vertex_array;
} post;

/* ---------- programs */

static void shader_header(struct xgpu_text *text)
{
#ifdef HALO_GL_ES
	xgpu_text_append(text,
		"#version %s\n"
		"precision highp float;\n"
		"precision highp int;\n"
		"precision highp sampler2D;\n",
		xgpu_capabilities.shading_language);
#else
	/* (macOS stops at OpenGL 4.1, as nv2a_psh.c says, and an older driver
	may be older: xgpu.h) */
	xgpu_text_append(text, "%s", XGPU_GL_VERSION_LINE);
#endif
}

/* one triangle over the whole viewport */
static const char vertex_source[] =
	"void main()\n"
	"{\n"
	"\tgl_Position = vec4(float((gl_VertexID & 1) << 2) - 1.0, float((gl_VertexID & 2) << 1) - 1.0, 0.0, 1.0);\n"
	"}\n";

static const char fxaa_source[] =
	"uniform sampler2D color_texture;\n"
	"/* 1 / width, 1 / height, width, height */\n"
	"uniform vec4 metrics;\n"
	"/* the rectangle's outermost texel centres, as texture coordinates */\n"
	"uniform vec4 bounds;\n"
	"out vec4 result;\n"
	"\n"
	"const float EDGE_THRESHOLD = 0.125;\n"
	"const float EDGE_THRESHOLD_MINIMUM = 0.0312;\n"
	"const float SUBPIXEL_QUALITY = 0.75;\n"
	"const int STEPS = 12;\n"
	"const float STEP_LENGTHS[12] = float[12](1.0, 1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0);\n"
	"\n"
	"vec3 color_at(vec2 position)\n"
	"{\n"
	"\treturn textureLod(color_texture, clamp(position, bounds.xy, bounds.zw), 0.0).rgb;\n"
	"}\n"
	"\n"
	"float luma_at(vec2 position)\n"
	"{\n"
	"\treturn dot(color_at(position), vec3(0.299, 0.587, 0.114));\n"
	"}\n"
	"\n"
	"void main()\n"
	"{\n"
	"\tvec2 position = gl_FragCoord.xy * metrics.xy;\n"
	"\tfloat luma = luma_at(position);\n"
	"\tfloat up = luma_at(position + vec2(0.0, -metrics.y));\n"
	"\tfloat down = luma_at(position + vec2(0.0, metrics.y));\n"
	"\tfloat left = luma_at(position + vec2(-metrics.x, 0.0));\n"
	"\tfloat right = luma_at(position + vec2(metrics.x, 0.0));\n"
	"\tfloat highest = max(luma, max(max(up, down), max(left, right)));\n"
	"\tfloat range = highest - min(luma, min(min(up, down), min(left, right)));\n"
	"\n"
	"\t/* no edge: the target has the pixel already */\n"
	"\tif (range < max(EDGE_THRESHOLD_MINIMUM, highest * EDGE_THRESHOLD))\n"
	"\t\tdiscard;\n"
	"\tfloat up_left = luma_at(position + vec2(-metrics.x, -metrics.y));\n"
	"\tfloat up_right = luma_at(position + vec2(metrics.x, -metrics.y));\n"
	"\tfloat down_left = luma_at(position + vec2(-metrics.x, metrics.y));\n"
	"\tfloat down_right = luma_at(position + vec2(metrics.x, metrics.y));\n"
	"\n"
	"\t/* how much the pixel stands out from its neighbourhood (a feature\n"
	"\tthinner than a pixel) */\n"
	"\tfloat average = (2.0 * (up + down + left + right) + up_left + up_right + down_left + down_right) / 12.0;\n"
	"\tfloat subpixel = smoothstep(0.0, 1.0, clamp(abs(average - luma) / range, 0.0, 1.0));\n"
	"\tsubpixel = subpixel * subpixel * SUBPIXEL_QUALITY;\n"
	"\n"
	"\t/* an edge along the rows where the luma changes more from row to row\n"
	"\tthan from column to column; across it, the side it changes more to */\n"
	"\tbool horizontal = abs(up_left + down_left - 2.0 * left) + 2.0 * abs(up + down - 2.0 * luma) +\n"
	"\t\tabs(up_right + down_right - 2.0 * right) >=\n"
	"\t\tabs(up_left + up_right - 2.0 * up) + 2.0 * abs(left + right - 2.0 * luma) +\n"
	"\t\tabs(down_left + down_right - 2.0 * down);\n"
	"\tfloat before = horizontal ? up : left;\n"
	"\tfloat after = horizontal ? down : right;\n"
	"\tbool before_steeper = abs(before - luma) >= abs(after - luma);\n"
	"\tfloat gradient = 0.25 * max(abs(before - luma), abs(after - luma));\n"
	"\tfloat edge_luma = 0.5 * ((before_steeper ? before : after) + luma);\n"
	"\tvec2 across = (horizontal ? vec2(0.0, metrics.y) : vec2(metrics.x, 0.0)) * (before_steeper ? -1.0 : 1.0);\n"
	"\tvec2 along = horizontal ? vec2(metrics.x, 0.0) : vec2(0.0, metrics.y);\n"
	"\n"
	"\t/* along the edge, half a pixel across, to where its luma ends either way */\n"
	"\tvec2 end_before = position + 0.5 * across - along;\n"
	"\tvec2 end_after = position + 0.5 * across + along;\n"
	"\tfloat luma_before = luma_at(end_before) - edge_luma;\n"
	"\tfloat luma_after = luma_at(end_after) - edge_luma;\n"
	"\tbool reached_before = abs(luma_before) >= gradient;\n"
	"\tbool reached_after = abs(luma_after) >= gradient;\n"
	"\tfor (int index = 1; index < STEPS && !(reached_before && reached_after); index++)\n"
	"\t{\n"
	"\t\tif (!reached_before)\n"
	"\t\t{\n"
	"\t\t\tend_before -= along * STEP_LENGTHS[index];\n"
	"\t\t\tluma_before = luma_at(end_before) - edge_luma;\n"
	"\t\t\treached_before = abs(luma_before) >= gradient;\n"
	"\t\t}\n"
	"\t\tif (!reached_after)\n"
	"\t\t{\n"
	"\t\t\tend_after += along * STEP_LENGTHS[index];\n"
	"\t\t\tluma_after = luma_at(end_after) - edge_luma;\n"
	"\t\t\treached_after = abs(luma_after) >= gradient;\n"
	"\t\t}\n"
	"\t}\n"
	"\n"
	"\t/* blended across the edge the more, the nearer the pixel is to an end;\n"
	"\tonly where the luma at that end changes the way the pixel's does */\n"
	"\tfloat distance_before = horizontal ? position.x - end_before.x : position.y - end_before.y;\n"
	"\tfloat distance_after = horizontal ? end_after.x - position.x : end_after.y - position.y;\n"
	"\tfloat pixel_offset = 0.5 - min(distance_before, distance_after) / (distance_before + distance_after);\n"
	"\tbool varies = ((distance_before < distance_after ? luma_before : luma_after) < 0.0) != (luma < edge_luma);\n"
	"\tresult = vec4(color_at(position + max(varies ? pixel_offset : 0.0, subpixel) * across), 1.0);\n"
	"}\n";

/* display.hdr's tone mapping (xgpu_tone_map.h), the pixel's own texel
alone */
static const char tone_map_source[] =
	"uniform sampler2D color_texture;\n"
	"/* the curve (xgpu.h), the exposure, the peak and the UI's white */\n"
	"uniform vec4 tone;\n"
	"out vec4 result;\n"
	"\n"
	XGPU_TONE_MAP_GLSL
	"\n"
	"void main()\n"
	"{\n"
	"\tresult = vec4(tone_map(texelFetch(color_texture, ivec2(gl_FragCoord.xy), 0).rgb, tone), 1.0);\n"
	"}\n";

/* the back buffer into the window: the window's rows are from the bottom */
static const char present_source[] =
	"uniform sampler2D color_texture;\n"
	"/* the window's rectangle: x, y, 1 / width, 1 / height */\n"
	"uniform vec4 rectangle;\n"
	"/* the output (xgpu.h), the paper white in its units, the UI's white and\n"
	"the peak in whites (xgpu_tone_map_encoding) */\n"
	"uniform vec4 encoding;\n"
	"out vec4 result;\n"
	"\n"
	"void main()\n"
	"{\n"
	"\tvec2 position = (gl_FragCoord.xy - rectangle.xy) * rectangle.zw;\n"
	"\tvec3 color = max(textureLod(color_texture, vec2(position.x, 1.0 - position.y), 0.0).rgb, vec3(0.0));\n"
	"\n"
	"\tif (encoding.x > 1.5)\n"
	"\t\tcolor = min(pow(color, vec3(2.2)) * encoding.z, vec3(encoding.w)) * encoding.y;\n"
	"\telse\n"
	"\t\tcolor = min(color, vec3(1.0));\n"
	"\tresult = vec4(color, 1.0);\n"
	"}\n";

#ifndef HALO_GL_ES
/* the main functions of SMAA's passes, after SMAA.hlsl; its vertex
functions' offsets are found for each pixel (the textures passed as SMAA
passes them: bgfx's Vulkan GLSL has a texture and a sampler for each,
d3d8_bgfx.inl) */
static const char *const smaa_mains[] =
{
	/* edges */
	"uniform sampler2D color_texture;\n"
	"out vec4 result;\n"
	"\n"
	"void main()\n"
	"{\n"
	"\tvec2 texcoord = gl_FragCoord.xy * metrics.xy;\n"
	"\tvec4 offset[3];\n"
	"\tSMAAEdgeDetectionVS(texcoord, offset);\n"
	"\tresult = vec4(SMAALumaEdgeDetectionPS(texcoord, offset, SMAATexturePass2D(color_texture)), 0.0, 0.0);\n"
	"}\n",
	/* weights */
	"uniform sampler2D edges_texture;\n"
	"uniform sampler2D area_texture;\n"
	"uniform sampler2D search_texture;\n"
	"out vec4 result;\n"
	"\n"
	"void main()\n"
	"{\n"
	"\tvec2 texcoord = gl_FragCoord.xy * metrics.xy;\n"
	"\tvec2 pixcoord;\n"
	"\tvec4 offset[3];\n"
	"\tSMAABlendingWeightCalculationVS(texcoord, pixcoord, offset);\n"
	"\tresult = SMAABlendingWeightCalculationPS(texcoord, pixcoord, offset,\n"
	"\t\tSMAATexturePass2D(edges_texture), SMAATexturePass2D(area_texture), SMAATexturePass2D(search_texture),\n"
	"\t\tvec4(0.0));\n"
	"}\n",
	/* blend */
	"uniform sampler2D color_texture;\n"
	"uniform sampler2D weights_texture;\n"
	"out vec4 result;\n"
	"\n"
	"void main()\n"
	"{\n"
	"\tvec2 texcoord = gl_FragCoord.xy * metrics.xy;\n"
	"\tvec4 offset;\n"
	"\tSMAANeighborhoodBlendingVS(texcoord, offset);\n"
	"\tresult = SMAANeighborhoodBlendingPS(texcoord, offset, SMAATexturePass2D(color_texture),\n"
	"\t\tSMAATexturePass2D(weights_texture));\n"
	"}\n",
};
#endif

char *xgpu_post_anti_alias_source(int pass, const char *smaa_language)
{
	struct xgpu_text text = { 0 };

	if (pass == 0)
	{
		xgpu_text_append(&text, "%s", fxaa_source);
		return text.buffer;
	}
#ifndef HALO_GL_ES
	if (pass >= 1 && pass <= 3 && xgpu_smaa_shader_size)
	{
		xgpu_text_append(&text,
			"%s"
			"uniform vec4 metrics;\n"
			"#define SMAA_RT_METRICS metrics\n"
			"#define SMAA_PRESET_HIGH 1\n"
			"%s\n%s",
			smaa_language ? smaa_language : "#define SMAA_GLSL_4 1\n", (const char *)xgpu_smaa_shader,
			smaa_mains[pass - 1]);
		return text.buffer;
	}
#endif
	return NULL;
}

unsigned char *xgpu_post_smaa_lookup(BOOL search, unsigned long *width, unsigned long *height,
	unsigned long *texel_size)
{
#ifndef HALO_GL_ES
	const unsigned int *stream = search ? xgpu_smaa_search_texture : xgpu_smaa_area_texture;
	unsigned long stream_size = search ? xgpu_smaa_search_texture_size : xgpu_smaa_area_texture_size;
	uLongf size;
	unsigned char *texels;
	int result;

	*width = search ? 64 : 160;
	*height = search ? 16 : 560;
	*texel_size = search ? 1 : 2;
	size = (uLongf)(*width * *height * *texel_size);
	if (!stream_size || (texels = malloc(size)) == NULL)
		return NULL;
	result = uncompress(texels, &size, (const Bytef *)stream, (uLong)stream_size);
	/* (the size says whether it is whole, as with the game's zlib 1.1,
	which could stop short of saying the stream had ended) */
	if ((result == Z_OK || result == Z_BUF_ERROR) && size == (uLongf)(*width * *height * *texel_size))
		return texels;
	free(texels);
#else
	(void)search, (void)width, (void)height, (void)texel_size;
#endif
	return NULL;
}

/* a program, its samplers given their texture units; 0 if it does not
build */
static GLuint program_build(int which)
{
	static const char *const names[NUMBER_OF_POST_PROGRAMS] =
	{
		"FXAA", "SMAA edge detection", "SMAA blending weight", "SMAA neighborhood blending",
		"HDR tone mapping", "HDR presentation"
	};
	static const struct
	{
		const char *name;
		GLint unit;
	} units[] =
	{
		{ "color_texture", 0 }, { "edges_texture", 0 }, { "area_texture", 1 },
		{ "search_texture", 2 }, { "weights_texture", 1 },
	};
	struct xgpu_text text = { 0 };
	GLuint fragment_shader, program;
	unsigned long index;

	if (!post.vertex_shader)
	{
		shader_header(&text);
		xgpu_text_append(&text, "%s", vertex_source);
		post.vertex_shader = xgpu_compile_shader(GL_VERTEX_SHADER, text.buffer, "post-process");
		text.length = 0;
	}
	shader_header(&text);
	if (which == _post_program_tone_map)
	{
		xgpu_text_append(&text, "%s", tone_map_source);
	}
	else if (which == _post_program_present)
	{
		xgpu_text_append(&text, "%s", present_source);
	}
	else
	{
		char *source = xgpu_post_anti_alias_source(which - _post_program_fxaa, NULL);

		if (!source)
		{
			platform_log("anti-aliasing: the build has no SMAA");
			free(text.buffer);
			return 0;
		}
		xgpu_text_append(&text, "%s", source);
		free(source);
	}
	fragment_shader = post.vertex_shader ?
		xgpu_compile_shader(GL_FRAGMENT_SHADER, text.buffer, names[which]) :
		0;
	free(text.buffer);
	if (!fragment_shader)
		return 0;
	program = xgpu_link_program(post.vertex_shader, fragment_shader, names[which]);
	glDeleteShader(fragment_shader);
	if (!program)
		return 0;
	glUseProgram(program);
	/* (a name the program does not have is location -1, which is ignored) */
	for (index = 0; index < sizeof(units) / sizeof(units[0]); index++)
		glUniform1i(glGetUniformLocation(program, units[index].name), units[index].unit);
	post.metrics[which] = glGetUniformLocation(program, "metrics");
	if (which == _post_program_fxaa)
		post.bounds = glGetUniformLocation(program, "bounds");
	else if (which == _post_program_tone_map)
		post.tone = glGetUniformLocation(program, "tone");
	else if (which == _post_program_present)
	{
		post.rectangle = glGetUniformLocation(program, "rectangle");
		post.encoding = glGetUniformLocation(program, "encoding");
	}
	return program;
}

/* ---------- textures */

static GLuint texture_new(GLenum format, unsigned long width, unsigned long height, GLenum data_format,
	const void *data)
{
	GLuint texture;

	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	/* (OpenGL ES takes a half float format's texels only as half floats) */
	glTexImage2D(GL_TEXTURE_2D, 0, (GLint)format, (GLsizei)width, (GLsizei)height, 0, data_format,
		format == GL_RGBA16F ? GL_HALF_FLOAT : GL_UNSIGNED_BYTE, data);
	return texture;
}

static GLuint framebuffer_new(GLuint texture)
{
	GLuint framebuffer;
	GLenum draw_buffer = GL_COLOR_ATTACHMENT0;

	glGenFramebuffers(1, &framebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
	glDrawBuffers(1, &draw_buffer);
	return framebuffer;
}

/* the passes' textures, of the target's size (SMAA's only for SMAA); color
is the target's format, so that the copy is exact */
static void textures_fit(BOOL smaa, GLenum format, unsigned long width, unsigned long height)
{
	if (post.width != width || post.height != height || post.color_format != format)
	{
		GLuint textures[3] = { post.color, post.edges, post.weights };
		GLuint framebuffers[3] = { post.color_framebuffer, post.edges_framebuffer, post.weights_framebuffer };

		glDeleteFramebuffers(3, framebuffers);
		glDeleteTextures(3, textures);
		post.color = post.edges = post.weights = 0;
		post.width = width;
		post.height = height;
		post.color_format = format;
		post.color = texture_new(format, width, height, GL_RGBA, NULL);
		post.color_framebuffer = framebuffer_new(post.color);
	}
	if (smaa && !post.edges)
	{
		post.edges = texture_new(GL_RG8, width, height, GL_RG, NULL);
		post.weights = texture_new(GL_RGBA8, width, height, GL_RGBA, NULL);
		post.edges_framebuffer = framebuffer_new(post.edges);
		post.weights_framebuffer = framebuffer_new(post.weights);
	}
}

#ifndef HALO_GL_ES
/* a lookup texture of SMAA's (xgpu_post_smaa_lookup); 0 if it does not
inflate */
static GLuint lookup_texture(BOOL search, GLenum format, GLenum data_format)
{
	unsigned long width, height, texel_size;
	unsigned char *texels = xgpu_post_smaa_lookup(search, &width, &height, &texel_size);
	GLuint texture = 0;

	if (texels)
	{
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		texture = texture_new(format, width, height, data_format, texels);
	}
	free(texels);
	return texture;
}
#endif

/* ---------- the passes */

static void texture_bind(GLuint unit, GLuint texture)
{
	glActiveTexture(GL_TEXTURE0 + unit);
	glBindTexture(GL_TEXTURE_2D, texture);
	glBindSampler(unit, post.sampler);
}

/* a program's triangle drawn into a framebuffer over the rectangle;
color_only keeps the framebuffer's alpha */
static void pass_draw(int which, GLuint framebuffer, const GLint corners[4], BOOL color_only)
{
	float metrics[4];

	metrics[0] = 1.0f / (float)post.width;
	metrics[1] = 1.0f / (float)post.height;
	metrics[2] = (float)post.width;
	metrics[3] = (float)post.height;
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glViewport(corners[0], corners[1], corners[2] - corners[0], corners[3] - corners[1]);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, color_only ? GL_FALSE : GL_TRUE);
	glUseProgram(post.programs[which]);
	glUniform4fv(post.metrics[which], 1, metrics);
	glDrawArrays(GL_TRIANGLES, 0, 3);
}

/* an intermediate emptied, all of it, so that no edge of another window's
pass is found: SMAA's passes write only where there is an edge */
static void intermediate_clear(GLuint framebuffer)
{
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
}

/* the sampler and the vertex array every pass uses */
static void common_prepare(void)
{
	if (!post.sampler)
	{
		glGenSamplers(1, &post.sampler);
		glSamplerParameteri(post.sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glSamplerParameteri(post.sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glSamplerParameteri(post.sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glSamplerParameteri(post.sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glGenVertexArrays(1, &post.vertex_array);
	}
}

/* a set's programs, built if they are not; FALSE (and the set failed) if one
does not build */
static BOOL programs_prepare(int set, int first, int last)
{
	int which;

	if (post.failed[set])
		return FALSE;
	for (which = first; which <= last; which++)
	{
		if (!post.programs[which] && !(post.programs[which] = program_build(which)))
		{
			post.failed[set] = TRUE;
			return FALSE;
		}
	}
	common_prepare();
	return TRUE;
}

/* the state a pass draws in, whatever the game's was */
static void pass_state(void)
{
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_CULL_FACE);
	glDisable(GL_POLYGON_OFFSET_FILL);
#ifndef HALO_GL_ES
	glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
#endif
	glBindVertexArray(post.vertex_array);
}

/* the target's pixels over the rectangle into color, read while the target
is drawn into */
static void color_copy(GLuint framebuffer, const GLint corners[4])
{
	glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, post.color_framebuffer);
	glBlitFramebuffer(corners[0], corners[1], corners[2], corners[3], corners[0], corners[1], corners[2], corners[3],
		GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

#if defined(__APPLE__) && !defined(HALO_IOS)
extern const unsigned int xgpu_fsr1_common[];
extern const unsigned int xgpu_fsr1_shader[];

/* Shared by GL and Metal. Integer fetches clamp to the viewport before
   sampling, including the four texels of each of EASU's reference gathers. */
char *xgpu_post_fsr_source(enum xgpu_fsr_pass pass, const char *sampler)
{
	struct xgpu_text text = { 0 };
	static const char common[] =
		"uniform vec4 fsr_source;\n"
		"uniform vec4 fsr_destination;\n"
		"out vec4 result;\n"
		"vec4 fsr_load(ivec2 pixel)\n"
		"{\n"
		"    ivec2 extent = ivec2(fsr_source.zw);\n"
		"    return texelFetch(FSR_TEXTURE, ivec2(fsr_source.xy) + clamp(pixel, ivec2(0), extent - 1), 0);\n"
		"}\n"
		"ivec2 fsr_pixel() { return ivec2(gl_FragCoord.xy - fsr_destination.xy); }\n"
		"vec4 fsr_linear(vec2 pixel)\n"
		"{\n"
		"    vec2 texel = fsr_source.xy + clamp(pixel, vec2(0.0), fsr_source.zw - 1.0);\n"
		"    return textureLod(FSR_TEXTURE, (texel + 0.5) / vec2(textureSize(FSR_TEXTURE, 0)), 0.0);\n"
		"}\n"
		"vec2 fsr_source_pixel()\n"
		"{\n"
		"    return (gl_FragCoord.xy - fsr_destination.xy) * (fsr_source.zw / fsr_destination.zw) - 0.5;\n"
		"}\n";
	static const char easu[] =
		"ivec2 fsr_gather_base(vec2 uv) { return ivec2(floor(uv * fsr_source.zw - 0.5)); }\n"
		"bool fsr_gather_inside(ivec2 base)\n"
		"{\n"
		"    return all(greaterThanEqual(base, ivec2(0))) && all(lessThan(base + 1, ivec2(fsr_source.zw)));\n"
		"}\n"
		"vec2 fsr_gather_uv(ivec2 base)\n"
		"{\n"
		"    return (fsr_source.xy + vec2(base) + 1.0) / vec2(textureSize(FSR_TEXTURE, 0));\n"
		"}\n"
		"vec4 fsr_gather_edge(ivec2 base, int channel)\n"
		"{\n"
		"    return vec4(fsr_load(base + ivec2(0, 1))[channel], fsr_load(base + ivec2(1, 1))[channel],\n"
		"                fsr_load(base + ivec2(1, 0))[channel], fsr_load(base)[channel]);\n"
		"}\n"
		"#define FSR_GATHER(base, channel) clamp((fsr_gather_inside(base) ? textureGather(FSR_TEXTURE, fsr_gather_uv(base), channel) : fsr_gather_edge(base, channel)) / fsr_peak.x, 0.0, 1.0)\n"
		"vec4 FsrEasuRF(vec2 uv) { ivec2 base = fsr_gather_base(uv); return FSR_GATHER(base, 0); }\n"
		"vec4 FsrEasuGF(vec2 uv) { ivec2 base = fsr_gather_base(uv); return FSR_GATHER(base, 1); }\n"
		"vec4 FsrEasuBF(vec2 uv) { ivec2 base = fsr_gather_base(uv); return FSR_GATHER(base, 2); }\n"
		"void main()\n"
		"{\n"
		"    uvec4 con0, con1, con2, con3;\n"
		"    FsrEasuCon(con0, con1, con2, con3, fsr_source.z, fsr_source.w,\n"
		"               fsr_source.z, fsr_source.w, fsr_destination.z, fsr_destination.w);\n"
		"    vec2 source_pixel = fsr_source_pixel();\n"
		"    // Supply the mapped center directly so exact texel boundaries round like xemu.\n"
		"    con0 = uvec4(0u, 0u, floatBitsToUint(source_pixel));\n"
		"    vec3 color;\n"
		"    FsrEasuF(color, uvec2(0), con0, con1, con2, con3);\n"
		"    result = vec4(color, fsr_load(ivec2(floor(source_pixel))).a);\n"
		"}\n";
	/* Match the floating-point math in xemu's EASU and keep AMD's
	   reference kernel and tap ordering. */
	static const char easu_precision[] =
		"float fsr_reciprocal(float value) { return value > 0.0 ? 1.0 / value : 0.0; }\n"
		"#define APrxLoRcpF1 fsr_reciprocal\n"
		"#define APrxLoRsqF1 inversesqrt\n";
	/* Contrast-adaptive sharpening with the center tap in the limiters.
	   Use xemu's strength convention, where 0.80 is 80% of the maximum. */
	static const char rcas[] =
		"void main()\n"
		"{\n"
		"    ivec2 pixel = fsr_pixel();\n"
		"    vec4 center = fsr_load(pixel);\n"
		"    vec3 top = fsr_load(pixel + ivec2(0, -1)).rgb;\n"
		"    vec3 left = fsr_load(pixel + ivec2(-1, 0)).rgb;\n"
		"    vec3 right = fsr_load(pixel + ivec2(1, 0)).rgb;\n"
		"    vec3 bottom = fsr_load(pixel + ivec2(0, 1)).rgb;\n"
		"    vec3 low = min(min(left, right), min(top, bottom));\n"
		"    vec3 high = max(max(left, right), max(top, bottom));\n"
		"    const vec3 epsilon = vec3(1.0 / 65536.0);\n"
		"    vec3 black_limit = -min(low, center.rgb) / max(4.0 * high, epsilon);\n"
		"    vec3 white_limit = (1.0 - max(high, center.rgb)) / min(4.0 * low - 4.0, -epsilon);\n"
		"    vec3 limits = max(black_limit, white_limit);\n"
		"    float lobe = 0.80 * clamp(max(max(limits.r, limits.g), limits.b), -0.1875, 0.0);\n"
		"    vec3 color = (center.rgb + lobe * (top + left + right + bottom)) / (1.0 + 4.0 * lobe);\n"
		"    result = vec4(clamp(color, 0.0, 1.0) * fsr_peak.x, center.a);\n"
		"}\n";
	/* The reference headers also build the packed constant for their FP16
	   path. macOS GLSL 4.10 lacks packHalf2x16, even for dead code. */
	static const char gl410[] =
		"#if __VERSION__ < 420\n"
		"uint fsr_pack_half(float value)\n"
		"{\n"
		"    uint sign = (floatBitsToUint(value) >> 16u) & 0x8000u;\n"
		"    float magnitude = abs(value);\n"
		"    if (isnan(value)) return sign | 0x7e00u;\n"
		"    if (magnitude >= 65520.0) return sign | 0x7c00u;\n"
		"    if (magnitude < exp2(-14.0)) return sign | uint(roundEven(magnitude * exp2(24.0)));\n"
		"    uint bits = floatBitsToUint(magnitude);\n"
		"    return sign | ((bits - 0x38000000u + 0xfffu + ((bits >> 13u) & 1u)) >> 13u);\n"
		"}\n"
		"uint fsr_pack_halves(vec2 values) { return fsr_pack_half(values.x) | (fsr_pack_half(values.y) << 16u); }\n"
		"#define packHalf2x16 fsr_pack_halves\n"
		"#endif\n";

	xgpu_text_append(&text, "uniform sampler2D %s;\n#define FSR_TEXTURE %s\n%s", sampler, sampler, common);
	if (pass == _xgpu_fsr_resize)
		xgpu_text_append(&text, "void main()\n{\n    result = fsr_linear(fsr_source_pixel());\n}\n");
	else if (pass == _xgpu_fsr_rcas)
		xgpu_text_append(&text, "uniform vec4 fsr_peak;\n%s", rcas);
	else
		xgpu_text_append(&text, "uniform vec4 fsr_peak;\n#define A_GPU 1\n#define A_GLSL 1\n#define FSR_EASU_F 1\n%s%s\n%s%s\n%s",
			gl410, (const char *)xgpu_fsr1_common, easu_precision, (const char *)xgpu_fsr1_shader, easu);
	return text.buffer;
}

static struct
{
	GLuint programs[NUMBER_OF_FSR_PASSES];
	GLint uniforms[NUMBER_OF_FSR_PASSES][3];
	GLuint textures[NUMBER_OF_FSR_TARGETS], framebuffers[NUMBER_OF_FSR_TARGETS];
	int size[NUMBER_OF_FSR_TARGETS][2];
	GLenum format;
	BOOL failed;
} fsr_gl;

static BOOL fsr_gl_programs(void)
{
	static const char *const names[] = { "FSR resize", "FSR EASU", "FSR RCAS" };
	struct xgpu_text text = { 0 };
	int pass;

	if (fsr_gl.failed)
		return FALSE;
	if (!post.vertex_shader)
	{
		shader_header(&text);
		xgpu_text_append(&text, "%s", vertex_source);
		post.vertex_shader = xgpu_compile_shader(GL_VERTEX_SHADER, text.buffer, "post-process");
	}
	for (pass = 0; post.vertex_shader && pass < NUMBER_OF_FSR_PASSES; pass++)
	{
		GLuint fragment, program;
		char *source;

		if (fsr_gl.programs[pass])
			continue;
		text.length = 0;
		shader_header(&text);
		source = xgpu_post_fsr_source(pass, "color_texture");
		xgpu_text_append(&text, "%s", source);
		free(source);
		fragment = xgpu_compile_shader(GL_FRAGMENT_SHADER, text.buffer, names[pass]);
		if (!fragment)
			break;
		program = xgpu_link_program(post.vertex_shader, fragment, names[pass]);
		glDeleteShader(fragment);
		if (!program)
			break;
		fsr_gl.programs[pass] = program;
		glUseProgram(program);
		glUniform1i(glGetUniformLocation(program, "color_texture"), 0);
		fsr_gl.uniforms[pass][0] = glGetUniformLocation(program, "fsr_source");
		fsr_gl.uniforms[pass][1] = glGetUniformLocation(program, "fsr_destination");
		fsr_gl.uniforms[pass][2] = glGetUniformLocation(program, "fsr_peak");
	}
	free(text.buffer);
	fsr_gl.failed = pass != NUMBER_OF_FSR_PASSES;
	if (!fsr_gl.failed)
		common_prepare();
	return !fsr_gl.failed;
}

void xgpu_post_fsr_release_targets(void)
{
	if (!fsr_gl.format)
		return;
	glDeleteFramebuffers(NUMBER_OF_FSR_TARGETS, fsr_gl.framebuffers);
	glDeleteTextures(NUMBER_OF_FSR_TARGETS, fsr_gl.textures);
	memset(fsr_gl.framebuffers, 0, sizeof(fsr_gl.framebuffers));
	memset(fsr_gl.textures, 0, sizeof(fsr_gl.textures));
	memset(fsr_gl.size, 0, sizeof(fsr_gl.size));
	fsr_gl.format = 0;
	xgpu_gl_state_invalidate();
}

BOOL xgpu_post_fsr_prepare(const struct xgpu_fsr_layout *layout, GLenum format)
{
	int target;

	if (!fsr_gl_programs())
		return FALSE;
	if (format != fsr_gl.format)
	{
		xgpu_post_fsr_release_targets();
		fsr_gl.format = format;
	}
	for (target = _xgpu_fsr_resolved; target < _xgpu_fsr_output; target++)
	{
		const int *size = layout->size[target];

		if (!memcmp(fsr_gl.size[target], size, sizeof(fsr_gl.size[target])))
			continue;
		glDeleteFramebuffers(1, &fsr_gl.framebuffers[target]);
		glDeleteTextures(1, &fsr_gl.textures[target]);
		fsr_gl.framebuffers[target] = fsr_gl.textures[target] = 0;
		memset(fsr_gl.size[target], 0, sizeof(fsr_gl.size[target]));
		if (!size[0])
			continue;
		fsr_gl.textures[target] = texture_new(format, size[0], size[1], GL_RGBA, NULL);
		fsr_gl.framebuffers[target] = framebuffer_new(fsr_gl.textures[target]);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			return FALSE;
		memcpy(fsr_gl.size[target], size, sizeof(fsr_gl.size[target]));
	}
	return TRUE;
}

void xgpu_post_fsr(const struct xgpu_fsr_draw *draws, int count, GLuint scene, GLuint output, float encoded_peak)
{
	int index;

	pass_state();
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	for (index = 0; index < count; index++)
	{
		const struct xgpu_fsr_draw *draw = &draws[index];
		const GLint *uniforms = fsr_gl.uniforms[draw->pass];
		const int *src = draw->source, *dst = draw->destination;

		glBindFramebuffer(GL_FRAMEBUFFER,
			draw->output == _xgpu_fsr_output ? output : fsr_gl.framebuffers[draw->output]);
		glViewport(dst[0], dst[1], dst[2], dst[3]);
		glUseProgram(fsr_gl.programs[draw->pass]);
		texture_bind(0, draw->input == _xgpu_fsr_scene ? scene : fsr_gl.textures[draw->input]);
		glUniform4f(uniforms[0], src[0], src[1], src[2], src[3]);
		glUniform4f(uniforms[1], dst[0], dst[1], dst[2], dst[3]);
		glUniform4f(uniforms[2], encoded_peak, 0, 0, 0);
		glDrawArrays(GL_TRIANGLES, 0, 3);
	}
}
#endif

BOOL xgpu_post_prepare(BOOL smaa)
{
	if (!(smaa ?
		programs_prepare(_post_set_smaa, _post_program_smaa_edges, _post_program_smaa_blend) :
		programs_prepare(_post_set_fxaa, _post_program_fxaa, _post_program_fxaa)))
	{
		return FALSE;
	}
#ifndef HALO_GL_ES
	if (smaa && !post.area)
	{
		post.area = lookup_texture(FALSE, GL_RG8, GL_RG);
		post.search = lookup_texture(TRUE, GL_R8, GL_RED);
		if (!post.area || !post.search)
		{
			platform_log("anti-aliasing: cannot inflate SMAA's lookup textures");
			post.failed[_post_set_smaa] = TRUE;
			return FALSE;
		}
	}
#endif
	return TRUE;
}

BOOL xgpu_post_prepare_hdr(void)
{
	return programs_prepare(_post_set_hdr, _post_program_tone_map, _post_program_present);
}

BOOL xgpu_post_anti_alias(BOOL smaa, GLuint framebuffer, GLenum format, unsigned long width,
	unsigned long height, const GLint corners[4])
{
	/* (made already, as the setting was chosen) */
	if (!xgpu_post_prepare(smaa))
		return FALSE;
	textures_fit(smaa, format, width, height);
	pass_state();
	color_copy(framebuffer, corners);

	if (!smaa)
	{
		float bounds[4];

		/* (split screen: no texel of the next window is read) */
		bounds[0] = ((float)corners[0] + 0.5f) / (float)width;
		bounds[1] = ((float)corners[1] + 0.5f) / (float)height;
		bounds[2] = ((float)corners[2] - 0.5f) / (float)width;
		bounds[3] = ((float)corners[3] - 0.5f) / (float)height;
		texture_bind(0, post.color);
		glUseProgram(post.programs[_post_program_fxaa]);
		glUniform4fv(post.bounds, 1, bounds);
		pass_draw(_post_program_fxaa, framebuffer, corners, TRUE);
	}
	else
	{
		intermediate_clear(post.edges_framebuffer);
		texture_bind(0, post.color);
		pass_draw(_post_program_smaa_edges, post.edges_framebuffer, corners, FALSE);

		intermediate_clear(post.weights_framebuffer);
		texture_bind(0, post.edges);
		texture_bind(1, post.area);
		texture_bind(2, post.search);
		pass_draw(_post_program_smaa_weights, post.weights_framebuffer, corners, FALSE);

		texture_bind(0, post.color);
		texture_bind(1, post.weights);
		pass_draw(_post_program_smaa_blend, framebuffer, corners, TRUE);
	}
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	return TRUE;
}

/* ---------- high dynamic range (xgpu_tone_map.h) */

void xgpu_tone_map_set(float tone[4], const struct xgpu_tone_mapping *tone_mapping)
{
	tone[0] = (float)tone_mapping->curve;
	tone[1] = tone_mapping->exposure;
	tone[2] = tone_mapping->peak >= 1.0f ? tone_mapping->peak : 1.0f;
	tone[3] = tone_mapping->ui > 0.0f ? tone_mapping->ui : 1.0f;
}

void xgpu_tone_map_encoding(float encoding[4], int output, float paper_white,
	const struct xgpu_tone_mapping *tone_mapping)
{
	encoding[0] = (float)output;
	encoding[1] = paper_white;
	encoding[2] = tone_mapping->ui > 0.0f ? tone_mapping->ui : 1.0f;
	encoding[3] = tone_mapping->peak >= 1.0f ? tone_mapping->peak : 1.0f;
}

BOOL xgpu_post_tone_map(GLuint source, GLuint destination, unsigned long width, unsigned long height,
	const GLint corners[4], const struct xgpu_tone_mapping *tone_mapping)
{
	float tone[4];

	if (!xgpu_post_prepare_hdr())
		return FALSE;
	textures_fit(FALSE, GL_RGBA16F, width, height);
	pass_state();
	color_copy(source, corners);

	xgpu_tone_map_set(tone, tone_mapping);
	texture_bind(0, post.color);
	glUseProgram(post.programs[_post_program_tone_map]);
	glUniform4fv(post.tone, 1, tone);
	/* (the color alone: the game keeps values of its own in alpha) */
	pass_draw(_post_program_tone_map, destination, corners, TRUE);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	return TRUE;
}

BOOL xgpu_post_present(GLuint texture, int x, int y, int width, int height, const float encoding[4])
{
	float rectangle[4];

	if (!xgpu_post_prepare_hdr() || width <= 0 || height <= 0)
		return FALSE;
	pass_state();
	rectangle[0] = (float)x;
	rectangle[1] = (float)y;
	rectangle[2] = 1.0f / (float)width;
	rectangle[3] = 1.0f / (float)height;
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(x, y, width, height);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	texture_bind(0, texture);
	glUseProgram(post.programs[_post_program_present]);
	glUniform4fv(post.rectangle, 1, rectangle);
	glUniform4fv(post.encoding, 1, encoding);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	return TRUE;
}
