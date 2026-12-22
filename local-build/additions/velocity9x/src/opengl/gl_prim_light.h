/* CPU fixed-function lighting, OpenGL 1.1 section 2.13. Included only by
 * gl_prim.c: no new cross-module interface or C runtime in the ICD. */
#ifdef __WATCOMC__
static double v9x_gl_prim_light_sqrt(double value);
#pragma aux v9x_gl_prim_light_sqrt = "fsqrt" parm [8087] value [8087] modify exact [];
static double v9x_gl_prim_light_cos(double value);
#pragma aux v9x_gl_prim_light_cos = "fcos" parm [8087] value [8087] modify exact [];
static double v9x_gl_prim_light_log2(double value);
#pragma aux v9x_gl_prim_light_log2 = "fld1" "fxch" "fyl2x" \
    parm [8087] value [8087] modify exact [];
static double v9x_gl_prim_light_exp2(double value);
#pragma aux v9x_gl_prim_light_exp2 = \
    "fld st(0)" "frndint" "fxch" "fsub st,st(1)" "f2xm1" \
    "fld1" "faddp st(1),st" "fscale" "fstp st(1)" \
    parm [8087] value [8087] modify exact [];
#else
#include <math.h>
#define v9x_gl_prim_light_sqrt sqrt
#define v9x_gl_prim_light_cos cos
#endif

static GLfloat v9x_gl_prim_light_pow(GLfloat base, GLfloat exponent)
{
    if (exponent == 0.0f) {
        return 1.0f;
    }
    if (!(base > 0.0f)) {
        return 0.0f;
    }
#ifdef __WATCOMC__
    return (GLfloat)v9x_gl_prim_light_exp2(
        v9x_gl_prim_light_log2((double)base) * (double)exponent);
#else
    return (GLfloat)pow((double)base, (double)exponent);
#endif
}

static GLfloat v9x_gl_prim_light_dot(const GLfloat *a, const GLfloat *b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static GLfloat v9x_gl_prim_light_unit(GLfloat *v)
{
    GLfloat length = (GLfloat)v9x_gl_prim_light_sqrt(
        (double)v9x_gl_prim_light_dot(v, v));
    unsigned int i;

    if (length > 0.0f) {
        for (i = 0u; i < 3u; ++i) {
            v[i] /= length;
        }
    }
    return length;
}

/* Inverse-transpose model-view normal. The cofactor matrix is already
 * transposed relative to the inverse; matrices here are column-major. */
static void v9x_gl_prim_light_normal(const GLfloat *m, const GLfloat *in,
                                    GLfloat *out)
{
    GLfloat cofactor[3][3];
    GLfloat determinant;
    unsigned int r;

    cofactor[0][0] = m[5] * m[10] - m[9] * m[6];
    cofactor[0][1] = m[9] * m[2] - m[1] * m[10];
    cofactor[0][2] = m[1] * m[6] - m[5] * m[2];
    cofactor[1][0] = m[8] * m[6] - m[4] * m[10];
    cofactor[1][1] = m[0] * m[10] - m[8] * m[2];
    cofactor[1][2] = m[4] * m[2] - m[0] * m[6];
    cofactor[2][0] = m[4] * m[9] - m[8] * m[5];
    cofactor[2][1] = m[8] * m[1] - m[0] * m[9];
    cofactor[2][2] = m[0] * m[5] - m[4] * m[1];
    determinant = m[0] * cofactor[0][0] + m[4] * cofactor[0][1] +
                  m[8] * cofactor[0][2];
    for (r = 0u; r < 3u; ++r) {
        if (determinant != 0.0f) {
            out[r] = (cofactor[r][0] * in[0] + cofactor[r][1] * in[1] +
                      cofactor[r][2] * in[2]) / determinant;
        } else {
            out[r] = m[r] * in[0] + m[4u + r] * in[1] + m[8u + r] * in[2];
        }
    }
}

static const GLfloat *v9x_gl_prim_light_term(const V9X_GL_STATE *state,
                                            const V9X_GL_LIGHTING *lighting,
                                            unsigned int face, GLenum term,
                                            const GLfloat *material,
                                            const GLfloat *color)
{
    GLenum selected = lighting->color_material_mode;
    GLenum selected_face = lighting->color_material_face;

    if (v9x_gl_state_cap(state, V9X_GL_COLOR_MATERIAL) &&
        (selected_face == V9X_GL_FRONT_AND_BACK ||
         selected_face == (face == 0u ? V9X_GL_FRONT : V9X_GL_BACK)) &&
        (selected == term || (selected == V9X_GL_AMBIENT_AND_DIFFUSE &&
          (term == V9X_GL_AMBIENT || term == V9X_GL_DIFFUSE)))) {
        return color;
    }
    return material;
}

static void v9x_gl_prim_light_face(const V9X_GL_STATE *state,
                                  const V9X_GL_LIGHTING *lighting,
                                  unsigned int face, const GLfloat *normal,
                                  const GLfloat *eye, const GLfloat *color,
                                  GLfloat *out)
{
    const V9X_GL_MATERIAL *material = &lighting->material[face];
    const GLfloat *ambient = v9x_gl_prim_light_term(state, lighting, face,
        V9X_GL_AMBIENT, material->ambient, color);
    const GLfloat *diffuse = v9x_gl_prim_light_term(state, lighting, face,
        V9X_GL_DIFFUSE, material->diffuse, color);
    const GLfloat *specular = v9x_gl_prim_light_term(state, lighting, face,
        V9X_GL_SPECULAR, material->specular, color);
    const GLfloat *emission = v9x_gl_prim_light_term(state, lighting, face,
        V9X_GL_EMISSION, material->emission, color);
    GLfloat view[3];
    unsigned int i;
    unsigned int k;

    view[0] = 0.0f;
    view[1] = 0.0f;
    view[2] = 1.0f;
    if (lighting->local_viewer) {
        for (k = 0u; k < 3u; ++k) {
            view[k] = -eye[k];
        }
        (void)v9x_gl_prim_light_unit(view);
    }
    for (k = 0u; k < 3u; ++k) {
        out[k] = emission[k] + ambient[k] * lighting->model_ambient[k];
    }
    out[3] = diffuse[3];
    for (i = 0u; i < V9X_GL_LIGHTS; ++i) {
        const V9X_GL_LIGHT *light = &lighting->light[i];
        GLfloat direction[3];
        GLfloat halfway[3];
        GLfloat factor = 1.0f;
        GLfloat dot;
        GLfloat spec = 0.0f;

        if (!v9x_gl_state_cap(state, V9X_GL_LIGHT0 + i)) {
            continue;
        }
        for (k = 0u; k < 3u; ++k) {
            direction[k] = light->position[k];
            if (light->position[3] != 0.0f) {
                direction[k] = direction[k] / light->position[3] - eye[k];
            }
        }
        if (light->position[3] != 0.0f) {
            GLfloat distance = v9x_gl_prim_light_unit(direction);
            GLfloat denominator = light->attenuation[0] + distance *
                (light->attenuation[1] + distance * light->attenuation[2]);

            factor = denominator > 0.0f ? 1.0f / denominator : 1.0f;
        } else {
            (void)v9x_gl_prim_light_unit(direction);
        }
        if (light->spot_cutoff != 180.0f) {
            GLfloat spot[3];
            GLfloat rho;
            GLfloat cutoff = (GLfloat)v9x_gl_prim_light_cos(
                (double)light->spot_cutoff * 0.017453292519943295);

            for (k = 0u; k < 3u; ++k) {
                spot[k] = light->spot_direction[k];
            }
            (void)v9x_gl_prim_light_unit(spot);
            rho = -v9x_gl_prim_light_dot(direction, spot);
            factor *= rho >= cutoff ?
                v9x_gl_prim_light_pow(rho, light->spot_exponent) : 0.0f;
        }
        dot = v9x_gl_prim_light_dot(normal, direction);
        if (dot > 0.0f) {
            for (k = 0u; k < 3u; ++k) {
                halfway[k] = direction[k] + view[k];
            }
            (void)v9x_gl_prim_light_unit(halfway);
            spec = v9x_gl_prim_light_pow(
                v9x_gl_prim_light_dot(normal, halfway), material->shininess);
        } else {
            dot = 0.0f;
        }
        for (k = 0u; k < 3u; ++k) {
            out[k] += factor * (ambient[k] * light->ambient[k] +
                dot * diffuse[k] * light->diffuse[k] +
                spec * specular[k] * light->specular[k]);
        }
    }
    for (k = 0u; k < 4u; ++k) {
        out[k] = out[k] < 0.0f ? 0.0f : (out[k] > 1.0f ? 1.0f : out[k]);
    }
}
