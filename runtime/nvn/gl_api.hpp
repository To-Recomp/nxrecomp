// Minimal OpenGL 4.5 core API: types, the enumerants the NVN back end uses, and a run-time loaded
// function table (no link-time dependency on any GL library; works with EGL, WGL or SDL loaders).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>

#if defined(_WIN32)
#define NXGL_CALL __stdcall
#else
#define NXGL_CALL
#endif

namespace nxrt::nvn::gl {

using GLenum = unsigned int; using GLuint = unsigned int; using GLint = int; using GLsizei = int;
using GLboolean = unsigned char; using GLbitfield = unsigned int; using GLfloat = float; using GLdouble = double;
using GLchar = char; using GLubyte = unsigned char; using GLintptr = std::ptrdiff_t; using GLsizeiptr = std::ptrdiff_t;
using GLint64 = int64_t; using GLuint64 = uint64_t;

enum : GLenum {
    GL_FALSE = 0, GL_TRUE = 1, GL_NONE = 0,
    GL_POINTS = 0, GL_LINES = 1, GL_LINE_LOOP = 2, GL_LINE_STRIP = 3, GL_TRIANGLES = 4, GL_TRIANGLE_STRIP = 5, GL_TRIANGLE_FAN = 6,
    GL_LINES_ADJACENCY = 0xA, GL_LINE_STRIP_ADJACENCY = 0xB, GL_TRIANGLES_ADJACENCY = 0xC, GL_TRIANGLE_STRIP_ADJACENCY = 0xD, GL_PATCHES = 0xE,
    GL_DEPTH_BUFFER_BIT = 0x100, GL_STENCIL_BUFFER_BIT = 0x400, GL_COLOR_BUFFER_BIT = 0x4000,
    GL_ZERO = 0, GL_ONE = 1, GL_SRC_COLOR = 0x300, GL_ONE_MINUS_SRC_COLOR = 0x301, GL_SRC_ALPHA = 0x302, GL_ONE_MINUS_SRC_ALPHA = 0x303,
    GL_DST_ALPHA = 0x304, GL_ONE_MINUS_DST_ALPHA = 0x305, GL_DST_COLOR = 0x306, GL_ONE_MINUS_DST_COLOR = 0x307, GL_SRC_ALPHA_SATURATE = 0x308,
    GL_CONSTANT_COLOR = 0x8001, GL_ONE_MINUS_CONSTANT_COLOR = 0x8002, GL_CONSTANT_ALPHA = 0x8003, GL_ONE_MINUS_CONSTANT_ALPHA = 0x8004,
    GL_SRC1_COLOR = 0x88F9, GL_ONE_MINUS_SRC1_COLOR = 0x88FA, GL_SRC1_ALPHA = 0x8589, GL_ONE_MINUS_SRC1_ALPHA = 0x88FB,
    GL_FUNC_ADD = 0x8006, GL_MIN = 0x8007, GL_MAX = 0x8008, GL_FUNC_SUBTRACT = 0x800A, GL_FUNC_REVERSE_SUBTRACT = 0x800B,
    GL_NEVER = 0x200, GL_LESS = 0x201, GL_EQUAL = 0x202, GL_LEQUAL = 0x203, GL_GREATER = 0x204, GL_NOTEQUAL = 0x205, GL_GEQUAL = 0x206, GL_ALWAYS = 0x207,
    GL_KEEP = 0x1E00, GL_REPLACE = 0x1E01, GL_INCR = 0x1E02, GL_DECR = 0x1E03, GL_INVERT = 0x150A, GL_INCR_WRAP = 0x8507, GL_DECR_WRAP = 0x8508,
    GL_FRONT = 0x404, GL_BACK = 0x405, GL_FRONT_AND_BACK = 0x408, GL_CW = 0x900, GL_CCW = 0x901,
    GL_POINT = 0x1B00, GL_LINE = 0x1B01, GL_FILL = 0x1B02,
    GL_CULL_FACE = 0xB44, GL_DEPTH_TEST = 0xB71, GL_STENCIL_TEST = 0xB90, GL_BLEND = 0xBE2, GL_COLOR_LOGIC_OP = 0xBF2, GL_SCISSOR_TEST = 0xC11,
    GL_POLYGON_OFFSET_POINT = 0x2A01, GL_POLYGON_OFFSET_LINE = 0x2A02, GL_POLYGON_OFFSET_FILL = 0x8037,
    GL_DEPTH_CLAMP = 0x864F, GL_PRIMITIVE_RESTART = 0x8F9D, GL_PRIMITIVE_RESTART_FIXED_INDEX = 0x8D69, GL_RASTERIZER_DISCARD = 0x8C89,
    GL_MULTISAMPLE = 0x809D, GL_SAMPLE_ALPHA_TO_COVERAGE = 0x809E, GL_SAMPLE_MASK = 0x8E51, GL_FRAMEBUFFER_SRGB = 0x8DB9,
    GL_PROGRAM_POINT_SIZE = 0x8642, GL_TEXTURE_CUBE_MAP_SEAMLESS = 0x884F, GL_DEPTH_BOUNDS_TEST_EXT = 0x8890,
    GL_BYTE = 0x1400, GL_UNSIGNED_BYTE = 0x1401, GL_SHORT = 0x1402, GL_UNSIGNED_SHORT = 0x1403, GL_INT = 0x1404, GL_UNSIGNED_INT = 0x1405,
    GL_FLOAT = 0x1406, GL_HALF_FLOAT = 0x140B, GL_DOUBLE = 0x140A, GL_FIXED = 0x140C, GL_INT_2_10_10_10_REV = 0x8D9F, GL_UNSIGNED_INT_2_10_10_10_REV = 0x8368,
    GL_UNSIGNED_INT_10F_11F_11F_REV = 0x8C3B, GL_UNSIGNED_SHORT_5_6_5 = 0x8363, GL_UNSIGNED_SHORT_4_4_4_4 = 0x8033, GL_UNSIGNED_SHORT_5_5_5_1 = 0x8034,
    GL_UNSIGNED_SHORT_1_5_5_5_REV = 0x8366, GL_UNSIGNED_SHORT_5_6_5_REV = 0x8364, GL_UNSIGNED_SHORT_4_4_4_4_REV = 0x8365, GL_UNSIGNED_INT_24_8 = 0x84FA,
    GL_FLOAT_32_UNSIGNED_INT_24_8_REV = 0x8DAD,
    GL_RED = 0x1903, GL_RG = 0x8227, GL_RGB = 0x1907, GL_RGBA = 0x1908, GL_BGRA = 0x80E1, GL_BGR = 0x80E0,
    GL_RED_INTEGER = 0x8D94, GL_RG_INTEGER = 0x8228, GL_RGB_INTEGER = 0x8D98, GL_RGBA_INTEGER = 0x8D99,
    GL_DEPTH_COMPONENT = 0x1902, GL_STENCIL_INDEX = 0x1901, GL_DEPTH_STENCIL = 0x84F9,
    GL_R8 = 0x8229, GL_R8_SNORM = 0x8F94, GL_R8UI = 0x8232, GL_R8I = 0x8231, GL_R16F = 0x822D, GL_R16 = 0x822A, GL_R16_SNORM = 0x8F98, GL_R16UI = 0x8234, GL_R16I = 0x8233,
    GL_R32F = 0x822E, GL_R32UI = 0x8236, GL_R32I = 0x8235, GL_RG8 = 0x822B, GL_RG8_SNORM = 0x8F95, GL_RG8UI = 0x8238, GL_RG8I = 0x8237,
    GL_RG16F = 0x822F, GL_RG16 = 0x822C, GL_RG16_SNORM = 0x8F99, GL_RG16UI = 0x823A, GL_RG16I = 0x8239, GL_RG32F = 0x8230, GL_RG32UI = 0x823C, GL_RG32I = 0x823B,
    GL_RGB8 = 0x8051, GL_RGB8_SNORM = 0x8F96, GL_RGB8UI = 0x8D7D, GL_RGB8I = 0x8D8F, GL_RGB16F = 0x881B, GL_RGB16 = 0x8054, GL_RGB16_SNORM = 0x8F9A,
    GL_RGB16UI = 0x8D77, GL_RGB16I = 0x8D89, GL_RGB32F = 0x8815, GL_RGB32UI = 0x8D71, GL_RGB32I = 0x8D83,
    GL_RGBA8 = 0x8058, GL_RGBA8_SNORM = 0x8F97, GL_RGBA8UI = 0x8D7C, GL_RGBA8I = 0x8D8E, GL_RGBA16F = 0x881A, GL_RGBA16 = 0x805B, GL_RGBA16_SNORM = 0x8F9B,
    GL_RGBA16UI = 0x8D76, GL_RGBA16I = 0x8D88, GL_RGBA32F = 0x8814, GL_RGBA32UI = 0x8D70, GL_RGBA32I = 0x8D82,
    GL_STENCIL_INDEX8 = 0x8D48, GL_DEPTH_COMPONENT16 = 0x81A5, GL_DEPTH_COMPONENT24 = 0x81A6, GL_DEPTH_COMPONENT32F = 0x8CAC, GL_DEPTH24_STENCIL8 = 0x88F0,
    GL_DEPTH32F_STENCIL8 = 0x8CAD, GL_SRGB8 = 0x8C41, GL_SRGB8_ALPHA8 = 0x8C43, GL_RGBA4 = 0x8056, GL_RGB5_A1 = 0x8057, GL_RGB565 = 0x8D62, GL_RGB10_A2 = 0x8059,
    GL_RGB10_A2UI = 0x906F, GL_R11F_G11F_B10F = 0x8C3A,
    GL_COMPRESSED_RGBA_S3TC_DXT1_EXT = 0x83F1, GL_COMPRESSED_RGBA_S3TC_DXT3_EXT = 0x83F2, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT = 0x83F3,
    GL_COMPRESSED_SRGB_S3TC_DXT1_EXT = 0x8C4C, GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT = 0x8C4D, GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT = 0x8C4E,
    GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT = 0x8C4F, GL_COMPRESSED_RED_RGTC1 = 0x8DBB, GL_COMPRESSED_SIGNED_RED_RGTC1 = 0x8DBC,
    GL_COMPRESSED_RG_RGTC2 = 0x8DBD, GL_COMPRESSED_SIGNED_RG_RGTC2 = 0x8DBE, GL_COMPRESSED_RGBA_BPTC_UNORM = 0x8E8C, GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM = 0x8E8D,
    GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT = 0x8E8E, GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT = 0x8E8F,
    GL_COMPRESSED_RGBA_ASTC_4x4_KHR = 0x93B0, GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR = 0x93D0,
    GL_TEXTURE_1D = 0xDE0, GL_TEXTURE_2D = 0xDE1, GL_TEXTURE_3D = 0x806F, GL_TEXTURE_1D_ARRAY = 0x8C18, GL_TEXTURE_2D_ARRAY = 0x8C1A, GL_TEXTURE_RECTANGLE = 0x84F5,
    GL_TEXTURE_CUBE_MAP = 0x8513, GL_TEXTURE_CUBE_MAP_ARRAY = 0x9009, GL_TEXTURE_BUFFER = 0x8C2A, GL_TEXTURE_2D_MULTISAMPLE = 0x9100, GL_TEXTURE_2D_MULTISAMPLE_ARRAY = 0x9102,
    GL_TEXTURE_MIN_FILTER = 0x2801, GL_TEXTURE_MAG_FILTER = 0x2800, GL_TEXTURE_WRAP_S = 0x2802, GL_TEXTURE_WRAP_T = 0x2803, GL_TEXTURE_WRAP_R = 0x8072,
    GL_TEXTURE_MIN_LOD = 0x813A, GL_TEXTURE_MAX_LOD = 0x813B, GL_TEXTURE_LOD_BIAS = 0x8501, GL_TEXTURE_COMPARE_MODE = 0x884C, GL_TEXTURE_COMPARE_FUNC = 0x884D,
    GL_COMPARE_REF_TO_TEXTURE = 0x884E, GL_TEXTURE_BORDER_COLOR = 0x1004, GL_TEXTURE_MAX_ANISOTROPY = 0x84FE, GL_TEXTURE_BASE_LEVEL = 0x813C, GL_TEXTURE_MAX_LEVEL = 0x813D,
    GL_TEXTURE_SWIZZLE_R = 0x8E42, GL_TEXTURE_SWIZZLE_G = 0x8E43, GL_TEXTURE_SWIZZLE_B = 0x8E44, GL_TEXTURE_SWIZZLE_A = 0x8E45, GL_DEPTH_STENCIL_TEXTURE_MODE = 0x90EA,
    GL_NEAREST = 0x2600, GL_LINEAR = 0x2601, GL_NEAREST_MIPMAP_NEAREST = 0x2700, GL_LINEAR_MIPMAP_NEAREST = 0x2701, GL_NEAREST_MIPMAP_LINEAR = 0x2702, GL_LINEAR_MIPMAP_LINEAR = 0x2703,
    GL_REPEAT = 0x2901, GL_CLAMP_TO_EDGE = 0x812F, GL_CLAMP_TO_BORDER = 0x812D, GL_MIRRORED_REPEAT = 0x8370, GL_MIRROR_CLAMP_TO_EDGE = 0x8743,
    GL_TEXTURE_REDUCTION_MODE_ARB = 0x9366, GL_WEIGHTED_AVERAGE_ARB = 0x9367,
    GL_ARRAY_BUFFER = 0x8892, GL_ELEMENT_ARRAY_BUFFER = 0x8893, GL_UNIFORM_BUFFER = 0x8A11, GL_SHADER_STORAGE_BUFFER = 0x90D2, GL_DRAW_INDIRECT_BUFFER = 0x8F3F,
    GL_PIXEL_PACK_BUFFER = 0x88EB, GL_PIXEL_UNPACK_BUFFER = 0x88EC, GL_COPY_READ_BUFFER = 0x8F36, GL_COPY_WRITE_BUFFER = 0x8F37,
    GL_DYNAMIC_STORAGE_BIT = 0x100, GL_MAP_READ_BIT = 1, GL_STREAM_DRAW = 0x88E0, GL_DYNAMIC_DRAW = 0x88E8,
    GL_FRAMEBUFFER = 0x8D40, GL_READ_FRAMEBUFFER = 0x8CA8, GL_DRAW_FRAMEBUFFER = 0x8CA9, GL_FRAMEBUFFER_COMPLETE = 0x8CD5,
    GL_COLOR_ATTACHMENT0 = 0x8CE0, GL_DEPTH_ATTACHMENT = 0x8D00, GL_STENCIL_ATTACHMENT = 0x8D20, GL_DEPTH_STENCIL_ATTACHMENT = 0x821A,
    GL_COLOR = 0x1800, GL_DEPTH = 0x1801, GL_STENCIL = 0x1802,
    GL_VERTEX_SHADER = 0x8B31, GL_FRAGMENT_SHADER = 0x8B30, GL_GEOMETRY_SHADER = 0x8DD9, GL_TESS_CONTROL_SHADER = 0x8E88, GL_TESS_EVALUATION_SHADER = 0x8E87, GL_COMPUTE_SHADER = 0x91B9,
    GL_COMPILE_STATUS = 0x8B81, GL_LINK_STATUS = 0x8B82, GL_INFO_LOG_LENGTH = 0x8B84,
    GL_VENDOR = 0x1F00, GL_RENDERER = 0x1F01, GL_VERSION = 0x1F02, GL_EXTENSIONS = 0x1F03, GL_NUM_EXTENSIONS = 0x821D, GL_MAJOR_VERSION = 0x821B, GL_MINOR_VERSION = 0x821C,
    GL_MAX_TEXTURE_SIZE = 0xD33, GL_MAX_UNIFORM_BLOCK_SIZE = 0x8A30, GL_MAX_TEXTURE_IMAGE_UNITS = 0x8872, GL_MAX_COLOR_ATTACHMENTS = 0x8CDF,
    GL_UNPACK_ALIGNMENT = 0xCF5, GL_PACK_ALIGNMENT = 0xD05, GL_UNPACK_ROW_LENGTH = 0xCF2, GL_UNPACK_IMAGE_HEIGHT = 0x806E,
    GL_LOWER_LEFT = 0x8CA1, GL_UPPER_LEFT = 0x8CA2, GL_NEGATIVE_ONE_TO_ONE = 0x935E, GL_ZERO_TO_ONE = 0x935F,
    GL_FIRST_VERTEX_CONVENTION = 0x8E4D, GL_LAST_VERTEX_CONVENTION = 0x8E4E,
    GL_ALL_BARRIER_BITS = 0xFFFFFFFFu, GL_TEXTURE_FETCH_BARRIER_BIT = 0x8, GL_SHADER_IMAGE_ACCESS_BARRIER_BIT = 0x20, GL_FRAMEBUFFER_BARRIER_BIT = 0x400,
    GL_ELEMENT_ARRAY_BARRIER_BIT = 2, GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT = 1, GL_UNIFORM_BARRIER_BIT = 4, GL_SHADER_STORAGE_BARRIER_BIT = 0x2000,
    GL_NO_ERROR = 0, GL_PROGRAM_SEPARABLE = 0x8258, GL_VERTEX_SHADER_BIT = 1, GL_FRAGMENT_SHADER_BIT = 2, GL_GEOMETRY_SHADER_BIT = 4,
    GL_TESS_CONTROL_SHADER_BIT = 8, GL_TESS_EVALUATION_SHADER_BIT = 0x10, GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT = 0x8A34,
    GL_MAX_UNIFORM_BUFFER_BINDINGS = 0x8A2F, GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS = 0x8B4D,
    GL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117,
};

// X-macro list of every entry point: X(return type, name, (parameters))
#define NXGL_FUNCTIONS(X) \
    X(GLenum, glGetError, ()) \
    X(const GLubyte*, glGetString, (GLenum)) \
    X(const GLubyte*, glGetStringi, (GLenum, GLuint)) \
    X(void, glGetIntegerv, (GLenum, GLint*)) \
    X(void, glEnable, (GLenum)) X(void, glDisable, (GLenum)) X(void, glEnablei, (GLenum, GLuint)) X(void, glDisablei, (GLenum, GLuint)) \
    X(void, glViewportArrayv, (GLuint, GLsizei, const GLfloat*)) X(void, glScissorArrayv, (GLuint, GLsizei, const GLint*)) \
    X(void, glDepthRangeArrayv, (GLuint, GLsizei, const GLdouble*)) X(void, glClipControl, (GLenum, GLenum)) \
    X(void, glBlendEquationSeparatei, (GLuint, GLenum, GLenum)) X(void, glBlendFuncSeparatei, (GLuint, GLenum, GLenum, GLenum, GLenum)) \
    X(void, glBlendColor, (GLfloat, GLfloat, GLfloat, GLfloat)) X(void, glColorMaski, (GLuint, GLboolean, GLboolean, GLboolean, GLboolean)) \
    X(void, glDepthMask, (GLboolean)) X(void, glDepthFunc, (GLenum)) X(void, glStencilFuncSeparate, (GLenum, GLenum, GLint, GLuint)) \
    X(void, glStencilOpSeparate, (GLenum, GLenum, GLenum, GLenum)) X(void, glStencilMaskSeparate, (GLenum, GLuint)) \
    X(void, glCullFace, (GLenum)) X(void, glFrontFace, (GLenum)) X(void, glPolygonMode, (GLenum, GLenum)) X(void, glPolygonOffset, (GLfloat, GLfloat)) \
    X(void, glLineWidth, (GLfloat)) X(void, glPointSize, (GLfloat)) X(void, glLogicOp, (GLenum)) X(void, glPrimitiveRestartIndex, (GLuint)) \
    X(void, glSampleMaski, (GLuint, GLbitfield)) X(void, glMinSampleShading, (GLfloat)) X(void, glProvokingVertex, (GLenum)) \
    X(void, glPatchParameteri, (GLenum, GLint)) X(void, glPatchParameterfv, (GLenum, const GLfloat*)) \
    X(GLuint, glCreateShader, (GLenum)) X(void, glShaderSource, (GLuint, GLsizei, const GLchar* const*, const GLint*)) X(void, glCompileShader, (GLuint)) \
    X(void, glGetShaderiv, (GLuint, GLenum, GLint*)) X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei*, GLchar*)) \
    X(GLuint, glCreateProgram, ()) X(void, glAttachShader, (GLuint, GLuint)) X(void, glLinkProgram, (GLuint)) \
    X(void, glGetProgramiv, (GLuint, GLenum, GLint*)) X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei*, GLchar*)) \
    X(void, glUseProgram, (GLuint)) X(void, glDeleteShader, (GLuint)) X(void, glDeleteProgram, (GLuint)) \
    X(void, glCreateTextures, (GLenum, GLsizei, GLuint*)) X(void, glGenTextures, (GLsizei, GLuint*)) X(void, glDeleteTextures, (GLsizei, const GLuint*)) \
    X(void, glTextureStorage1D, (GLuint, GLsizei, GLenum, GLsizei)) X(void, glTextureStorage2D, (GLuint, GLsizei, GLenum, GLsizei, GLsizei)) \
    X(void, glTextureStorage3D, (GLuint, GLsizei, GLenum, GLsizei, GLsizei, GLsizei)) \
    X(void, glTextureStorage2DMultisample, (GLuint, GLsizei, GLenum, GLsizei, GLsizei, GLboolean)) \
    X(void, glTextureSubImage1D, (GLuint, GLint, GLint, GLsizei, GLenum, GLenum, const void*)) \
    X(void, glTextureSubImage2D, (GLuint, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*)) \
    X(void, glTextureSubImage3D, (GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void*)) \
    X(void, glCompressedTextureSubImage2D, (GLuint, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei, const void*)) \
    X(void, glCompressedTextureSubImage3D, (GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLsizei, const void*)) \
    X(void, glGetTextureSubImage, (GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, GLsizei, void*)) \
    X(void, glGetTextureImage, (GLuint, GLint, GLenum, GLenum, GLsizei, void*)) \
    X(void, glTextureParameteri, (GLuint, GLenum, GLint)) X(void, glTextureParameterf, (GLuint, GLenum, GLfloat)) \
    X(void, glTextureParameterfv, (GLuint, GLenum, const GLfloat*)) X(void, glTextureParameteriv, (GLuint, GLenum, const GLint*)) \
    X(void, glBindTextureUnit, (GLuint, GLuint)) X(void, glCreateSamplers, (GLsizei, GLuint*)) X(void, glDeleteSamplers, (GLsizei, const GLuint*)) \
    X(void, glSamplerParameteri, (GLuint, GLenum, GLint)) X(void, glSamplerParameterf, (GLuint, GLenum, GLfloat)) X(void, glSamplerParameterfv, (GLuint, GLenum, const GLfloat*)) \
    X(void, glSamplerParameterIiv, (GLuint, GLenum, const GLint*)) X(void, glSamplerParameterIuiv, (GLuint, GLenum, const GLuint*)) \
    X(void, glBindSampler, (GLuint, GLuint)) \
    X(void, glCreateBuffers, (GLsizei, GLuint*)) X(void, glDeleteBuffers, (GLsizei, const GLuint*)) \
    X(void, glNamedBufferStorage, (GLuint, GLsizeiptr, const void*, GLbitfield)) X(void, glNamedBufferData, (GLuint, GLsizeiptr, const void*, GLenum)) \
    X(void, glNamedBufferSubData, (GLuint, GLintptr, GLsizeiptr, const void*)) X(void, glGetNamedBufferSubData, (GLuint, GLintptr, GLsizeiptr, void*)) \
    X(void, glBindBuffer, (GLenum, GLuint)) X(void, glBindBufferRange, (GLenum, GLuint, GLuint, GLintptr, GLsizeiptr)) \
    X(void, glCreateVertexArrays, (GLsizei, GLuint*)) X(void, glDeleteVertexArrays, (GLsizei, const GLuint*)) X(void, glBindVertexArray, (GLuint)) \
    X(void, glEnableVertexArrayAttrib, (GLuint, GLuint)) X(void, glDisableVertexArrayAttrib, (GLuint, GLuint)) \
    X(void, glVertexArrayAttribFormat, (GLuint, GLuint, GLint, GLenum, GLboolean, GLuint)) X(void, glVertexArrayAttribIFormat, (GLuint, GLuint, GLint, GLenum, GLuint)) \
    X(void, glVertexArrayAttribBinding, (GLuint, GLuint, GLuint)) X(void, glVertexArrayVertexBuffer, (GLuint, GLuint, GLuint, GLintptr, GLsizei)) \
    X(void, glVertexArrayBindingDivisor, (GLuint, GLuint, GLuint)) X(void, glVertexArrayElementBuffer, (GLuint, GLuint)) \
    X(void, glCreateFramebuffers, (GLsizei, GLuint*)) X(void, glDeleteFramebuffers, (GLsizei, const GLuint*)) X(void, glBindFramebuffer, (GLenum, GLuint)) \
    X(void, glNamedFramebufferTexture, (GLuint, GLenum, GLuint, GLint)) X(void, glNamedFramebufferTextureLayer, (GLuint, GLenum, GLuint, GLint, GLint)) \
    X(void, glNamedFramebufferDrawBuffers, (GLuint, GLsizei, const GLenum*)) X(void, glNamedFramebufferReadBuffer, (GLuint, GLenum)) \
    X(GLenum, glCheckNamedFramebufferStatus, (GLuint, GLenum)) \
    X(void, glClearNamedFramebufferfv, (GLuint, GLenum, GLint, const GLfloat*)) X(void, glClearNamedFramebufferiv, (GLuint, GLenum, GLint, const GLint*)) \
    X(void, glClearNamedFramebufferuiv, (GLuint, GLenum, GLint, const GLuint*)) X(void, glClearNamedFramebufferfi, (GLuint, GLenum, GLint, GLfloat, GLint)) \
    X(void, glBlitNamedFramebuffer, (GLuint, GLuint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
    X(void, glDrawArraysInstancedBaseInstance, (GLenum, GLint, GLsizei, GLsizei, GLuint)) \
    X(void, glDrawElementsInstancedBaseVertexBaseInstance, (GLenum, GLsizei, GLenum, const void*, GLsizei, GLint, GLuint)) \
    X(void, glMultiDrawArraysIndirect, (GLenum, const void*, GLsizei, GLsizei)) X(void, glMultiDrawElementsIndirect, (GLenum, GLenum, const void*, GLsizei, GLsizei)) \
    X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*)) X(void, glMemoryBarrier, (GLbitfield)) X(void, glFinish, ()) X(void, glGenQueries, (GLsizei, GLuint*)) X(void, glBeginQuery, (GLenum, GLuint)) X(void, glEndQuery, (GLenum)) X(void, glGetQueryObjectuiv, (GLuint, GLenum, GLuint*)) X(void, glFlush, ()) X(void, glDebugMessageCallback, (void*, const void*)) X(void*, glFenceSync, (GLenum, GLbitfield)) X(GLenum, glClientWaitSync, (void*, GLbitfield, GLuint64)) X(void, glDeleteSync, (void*)) \
    X(void, glCopyImageSubData, (GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei)) \
    X(void, glDispatchCompute, (GLuint, GLuint, GLuint)) X(void, glPixelStorei, (GLenum, GLint)) \
    X(void, glTextureView, (GLuint, GLenum, GLuint, GLenum, GLuint, GLuint, GLuint, GLuint)) \
    X(void, glTextureBuffer, (GLuint, GLenum, GLuint)) X(void, glBindImageTexture, (GLuint, GLuint, GLint, GLboolean, GLint, GLenum, GLenum)) \
    X(void, glGetUniformiv, (GLuint, GLint, GLint*)) X(GLint, glGetUniformLocation, (GLuint, const GLchar*)) X(void, glUniform1i, (GLint, GLint)) \
    X(void, glCreateProgramPipelines, (GLsizei, GLuint*)) X(void, glDeleteProgramPipelines, (GLsizei, const GLuint*)) X(void, glBindProgramPipeline, (GLuint)) \
    X(void, glUseProgramStages, (GLuint, GLbitfield, GLuint)) X(void, glProgramParameteri, (GLuint, GLenum, GLint)) \
    X(void, glClearTexSubImage, (GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void*)) \
    X(void, glGetQueryiv, (GLenum, GLenum, GLint*)) \
    X(void, glDepthBoundsEXT, (GLdouble, GLdouble))

#define X(ret, name, params) using PFN_##name = ret (NXGL_CALL*) params;
NXGL_FUNCTIONS(X)
#undef X

struct Api {
#define X(ret, name, params) PFN_##name name = nullptr;
    NXGL_FUNCTIONS(X)
#undef X
    // Fills every pointer from `get` (a wglGetProcAddress/eglGetProcAddress style loader). Returns the name of the first
    // missing mandatory entry point, or nullptr if all resolved. glDepthBoundsEXT is optional.
    template <class Get> const char* load(Get&& get) {
        const char* missing = nullptr;
#define X(ret, name, params) name = reinterpret_cast<PFN_##name>(get(#name)); if (!name && !missing && std::string_view(#name) != "glDepthBoundsEXT") missing = #name;
        NXGL_FUNCTIONS(X)
#undef X
        return missing;
    }
};

} // namespace nxrt::nvn::gl
