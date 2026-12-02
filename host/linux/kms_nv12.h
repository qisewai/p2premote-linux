#pragma once

#include <GLES2/gl2.h>

namespace p2premote::linux_host::kms {

// Pack four bytes per rendered pixel so the GPU can produce both NV12 planes
// in a single framebuffer readback. Input is a full, unscaled scanout.
class Nv12Readback {
public:
    bool Prepare(int width, int height) {
        if ((width % 4) || (height % 2) || disabled_) return false;
        if (!program_ && !Initialize()) {
            disabled_ = true;
            return false;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
        if (width_ != width || height_ != height) {
            width_ = width;
            height_ = height;
            glBindTexture(GL_TEXTURE_2D, packed_);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width / 4, height + height / 2, 0,
                GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, packed_, 0);
        }
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) return true;
        disabled_ = true;
        glGetError();
        return false;
    }

    bool Read(GLuint source, void* data) {
        constexpr GLfloat triangle[]{-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f};
        glUseProgram(program_);
        glUniform2f(size_, width_, height_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, source);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glViewport(0, 0, width_ / 4, height_ + height_ / 2);
        glDisable(GL_DITHER);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, triangle);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glDisableVertexAttribArray(0);
        glReadPixels(0, 0, width_ / 4, height_ + height_ / 2, GL_RGBA, GL_UNSIGNED_BYTE, data);
        if (glGetError() == GL_NO_ERROR) return true;
        disabled_ = true;
        return false;
    }

    void Destroy() {
        if (program_) glDeleteProgram(program_);
        glDeleteFramebuffers(1, &framebuffer_);
        glDeleteTextures(1, &packed_);
    }

private:
    static GLuint Compile(GLenum type, const char* source) {
        const auto shader = glCreateShader(type);
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        GLint compiled{};
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        if (compiled) return shader;
        glDeleteShader(shader);
        return 0;
    }

    bool Initialize() {
        constexpr auto vertex = R"(
            attribute vec2 position;
            void main() { gl_Position = vec4(position, 0.0, 1.0); }
        )";
        // BT.709 limited range, matching Windows D3D11 and shared CPU BGRA->NV12 conversion.
        constexpr auto fragment = R"(
            precision highp float;
            uniform sampler2D video;
            uniform vec2 image_size;
            vec3 rgb(float x, float y) {
                return texture2D(video, vec2(x, y) / image_size).rgb;
            }
            float luma(float x, float y) {
                return 16.0 / 255.0 + dot(rgb(x, y), vec3(0.182586, 0.614231, 0.062007));
            }
            vec2 chroma(float x, float y) {
                vec3 c = rgb(x, y);
                return vec2(128.0 / 255.0) + vec2(
                    dot(c, vec3(-0.100644, -0.338572, 0.439216)),
                    dot(c, vec3(0.439216, -0.398942, -0.040274)));
            }
            void main() {
                float x = gl_FragCoord.x * 4.0 - 2.0;
                float y = gl_FragCoord.y;
                if (y < image_size.y) {
                    gl_FragColor = vec4(luma(x + 0.5, y), luma(x + 1.5, y),
                        luma(x + 2.5, y), luma(x + 3.5, y));
                } else {
                    y = (y - image_size.y) * 2.0;
                    gl_FragColor = vec4(chroma(x + 1.0, y), chroma(x + 3.0, y));
                }
            }
        )";
        const auto vs = Compile(GL_VERTEX_SHADER, vertex);
        const auto fs = Compile(GL_FRAGMENT_SHADER, fragment);
        if (vs && fs) {
            program_ = glCreateProgram();
            glAttachShader(program_, vs);
            glAttachShader(program_, fs);
            glBindAttribLocation(program_, 0, "position");
            glLinkProgram(program_);
        }
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        GLint linked{};
        if (program_) glGetProgramiv(program_, GL_LINK_STATUS, &linked);
        if (!linked) return false;
        glUseProgram(program_);
        glUniform1i(glGetUniformLocation(program_, "video"), 0);
        size_ = glGetUniformLocation(program_, "image_size");
        glGenTextures(1, &packed_);
        glGenFramebuffers(1, &framebuffer_);
        return true;
    }

    GLuint program_{}, framebuffer_{}, packed_{};
    GLint size_{};
    int width_{}, height_{};
    bool disabled_{};
};

} // namespace p2premote::linux_host::kms
