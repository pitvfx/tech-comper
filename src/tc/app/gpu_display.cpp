#include "tc/app/gpu_display.h"

#include <QCoreApplication>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QSurfaceFormat>
#include <QThread>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace tc::app {

namespace {

std::atomic<bool> gEnabled{true};
std::mutex gInstanceMutex;
GpuDisplay* gInstance = nullptr;
bool gTried = false;
QString gReason;

const char* kVertex = R"(
void main() {
    // One triangle over the whole viewport.
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

// The image's three planes, the lut (4097 bytes as a 4097 x 1 R8 texture: k / 255), OCIO's
// function, then the lut lookup exactly as the CPU does it (floor(v * 4096), clamped; NaN: 0).
const char* kFragmentHead = R"(
uniform sampler2D tc_r;
uniform sampler2D tc_g;
uniform sampler2D tc_b;
uniform sampler2D tc_lut;
out vec4 tc_out;
)";

const char* kFragmentMain = R"(
float tc_q(float v) {
    float s = v * 4096.0;
    int i = s > 0.0 ? (s >= 4096.0 ? 4096 : int(s)) : 0;
    return texelFetch(tc_lut, ivec2(i, 0), 0).r;
}
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 c = vec4(texelFetch(tc_r, p, 0).r, texelFetch(tc_g, p, 0).r, texelFetch(tc_b, p, 0).r, 1.0);
    c = ocioDisplay(c);
    tc_out = vec4(tc_q(c.b), tc_q(c.g), tc_q(c.r), 1.0);  // read back as RGBA bytes: QImage's B, G, R, A
}
)";

}  // namespace

struct GpuDisplay::Impl {
    // The thread that owns the context: runs jobs from the queue with the context current.
    class Worker : public QThread {
    public:
        explicit Worker(Impl& impl) : impl_(impl) {}
        void run() override { impl_.loop(); }

    private:
        Impl& impl_;
    };

    struct Program {
        GLuint program = 0;
        std::vector<GLuint> textures;  // OCIO's, on units 4, 5, ...
        std::vector<GLenum> targets;
        std::vector<GLint> units;
    };

    QOffscreenSurface surface;
    std::unique_ptr<QOpenGLContext> context;
    QOpenGLExtraFunctions* gl = nullptr;
    QString renderer, error;
    std::unique_ptr<Worker> worker;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::function<void()>> jobs;
    bool quit = false;
    std::promise<bool> ready;
    bool shared = false;  // in the global share group: upload() works

    // GL objects (worker thread only).
    GLuint vao = 0, fbo = 0, target = 0, planes[3] = {0, 0, 0}, lutTex = 0, pbo = 0, upbo = 0;
    GLsizeiptr pboBytes = 0, upboBytes = 0;
    // glBufferStorage (OpenGL 4.4 / ARB_buffer_storage), when the driver has it.
    using BufferStorage = void (*)(GLenum, GLsizeiptr, const void*, GLbitfield);
    BufferStorage bufferStorage = nullptr;
    static constexpr GLbitfield kMapReadBit = 0x0001, kClientStorageBit = 0x0200;
    int targetW = 0, targetH = 0, planeW = 0, planeH = 0;
    GLint maxSize = 0;
    std::map<std::string, Program> programs;  // by OCIO's cache id
    std::array<std::uint8_t, 4097> lutLoaded{};
    bool lutValid = false;

    void loop() {
        context = std::make_unique<QOpenGLContext>();
        context->setFormat(surface.format());
        if (QOpenGLContext* share = QOpenGLContext::globalShareContext()) {
            context->setShareContext(share);
            shared = true;
        }
        bool ok = context->create() && context->makeCurrent(&surface);
        if (ok) {
            gl = context->extraFunctions();
            // The version the driver gives (the context's format may report what was asked for).
            const char* v = reinterpret_cast<const char*>(gl->glGetString(GL_VERSION));
            int major = 0, minor = 0;
            if (v) std::sscanf(v, "%d.%d", &major, &minor);
            ok = !context->isOpenGLES() && major >= 4;  // GLSL 4.0: OCIO's shader language here
            if (ok) {
                renderer = QString("%1, OpenGL %2").arg(reinterpret_cast<const char*>(gl->glGetString(GL_RENDERER)), v);
                gl->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxSize);
                if (major > 4 || (major == 4 && minor >= 4) || context->hasExtension("GL_ARB_buffer_storage"))
                    bufferStorage = reinterpret_cast<BufferStorage>(context->getProcAddress("glBufferStorage"));
                gl->glGenVertexArrays(1, &vao);
                gl->glGenFramebuffers(1, &fbo);
            } else {
                error = QString("OpenGL 4.0 or later is needed (the driver gives %1)").arg(v ? v : "nothing");
            }
        } else {
            error = "no OpenGL context";
        }
        ready.set_value(ok);
        if (!ok) return;
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return quit || !jobs.empty(); });
                if (quit && jobs.empty()) break;
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            job();
        }
        for (auto& [id, p] : programs) release(p);
        GLuint tex[] = {target, planes[0], planes[1], planes[2], lutTex};
        gl->glDeleteTextures(5, tex);
        gl->glDeleteFramebuffers(1, &fbo);
        if (pbo) gl->glDeleteBuffers(1, &pbo);
        if (upbo) gl->glDeleteBuffers(1, &upbo);
        gl->glDeleteVertexArrays(1, &vao);
        context->doneCurrent();
        context.reset();
    }

    void release(Program& p) {
        if (p.program) gl->glDeleteProgram(p.program);
        if (!p.textures.empty()) gl->glDeleteTextures(GLsizei(p.textures.size()), p.textures.data());
        p = Program();
    }

    GLuint compile(GLenum type, const std::string& text) {
        const GLuint s = gl->glCreateShader(type);
        const char* src = text.c_str();
        gl->glShaderSource(s, 1, &src, nullptr);
        gl->glCompileShader(s);
        GLint ok = 0;
        gl->glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[2048] = {};
            gl->glGetShaderInfoLog(s, sizeof log, nullptr, log);
            error = QString("shader: %1").arg(log);
            gl->glDeleteShader(s);
            return 0;
        }
        return s;
    }

    // The program for this shader (compiled once per OCIO cache id).
    Program* program(const color::GpuShader& shader) {
        if (auto it = programs.find(shader.cacheId); it != programs.end()) return &it->second;
        if (programs.size() >= 8) {
            release(programs.begin()->second);
            programs.erase(programs.begin());
        }
        const std::string version = "#version 400 core\n";
        const GLuint vs = compile(GL_VERTEX_SHADER, version + kVertex);
        const GLuint fs = vs ? compile(GL_FRAGMENT_SHADER, version + kFragmentHead + shader.text + kFragmentMain) : 0;
        if (!fs) {
            if (vs) gl->glDeleteShader(vs);
            return nullptr;
        }
        Program p;
        p.program = gl->glCreateProgram();
        gl->glAttachShader(p.program, vs);
        gl->glAttachShader(p.program, fs);
        gl->glLinkProgram(p.program);
        gl->glDeleteShader(vs);
        gl->glDeleteShader(fs);
        GLint ok = 0;
        gl->glGetProgramiv(p.program, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[2048] = {};
            gl->glGetProgramInfoLog(p.program, sizeof log, nullptr, log);
            error = QString("link: %1").arg(log);
            release(p);
            return nullptr;
        }
        gl->glUseProgram(p.program);
        // OCIO's LUTs, on units 4 and up.
        GLint unit = 4;
        for (const color::GpuShader::Texture& t : shader.textures) {
            GLuint tex = 0;
            gl->glGenTextures(1, &tex);
            const GLenum targetKind = t.depth > 0 ? GL_TEXTURE_3D : GL_TEXTURE_2D;
            gl->glActiveTexture(GL_TEXTURE0 + GLenum(unit));
            gl->glBindTexture(targetKind, tex);
            const GLint filter = t.linear ? GL_LINEAR : GL_NEAREST;
            gl->glTexParameteri(targetKind, GL_TEXTURE_MIN_FILTER, filter);
            gl->glTexParameteri(targetKind, GL_TEXTURE_MAG_FILTER, filter);
            gl->glTexParameteri(targetKind, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl->glTexParameteri(targetKind, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            if (t.depth > 0) {
                gl->glTexParameteri(targetKind, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
                gl->glTexImage3D(GL_TEXTURE_3D, 0, GL_RGB32F, t.width, t.height, t.depth, 0, GL_RGB, GL_FLOAT, t.values.data());
            } else {
                gl->glTexImage2D(GL_TEXTURE_2D, 0, t.rgb ? GL_RGB32F : GL_R32F, t.width, std::max(1, t.height), 0, t.rgb ? GL_RGB : GL_RED,
                                 GL_FLOAT, t.values.data());
            }
            gl->glUniform1i(gl->glGetUniformLocation(p.program, t.sampler.c_str()), unit);
            p.textures.push_back(tex);
            p.targets.push_back(targetKind);
            p.units.push_back(unit);
            ++unit;
        }
        for (const color::GpuShader::Uniform& u : shader.uniforms) {
            const GLint at = gl->glGetUniformLocation(p.program, u.name.c_str());
            if (at < 0) continue;
            switch (u.kind) {
                case color::GpuShader::Uniform::Float: gl->glUniform1f(at, u.floats[0]); break;
                case color::GpuShader::Uniform::Bool: gl->glUniform1i(at, u.ints[0]); break;
                case color::GpuShader::Uniform::Float3: gl->glUniform3f(at, u.floats[0], u.floats[1], u.floats[2]); break;
                case color::GpuShader::Uniform::FloatArray: gl->glUniform1fv(at, GLsizei(u.floats.size()), u.floats.data()); break;
                case color::GpuShader::Uniform::IntArray: gl->glUniform1iv(at, GLsizei(u.ints.size()), u.ints.data()); break;
            }
        }
        for (int k = 0; k < 3; ++k) gl->glUniform1i(gl->glGetUniformLocation(p.program, k == 0 ? "tc_r" : k == 1 ? "tc_g" : "tc_b"), k);
        gl->glUniform1i(gl->glGetUniformLocation(p.program, "tc_lut"), 3);
        return &programs.emplace(shader.cacheId, std::move(p)).first->second;
    }

    static void params(QOpenGLExtraFunctions* f) {
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    // Into `image` (read back), or with `into` (a texture of w x h) into that texture, nothing read.
    bool convert(const color::GpuShader& shader, int w, int h, const Fill& fill, const std::array<std::uint8_t, 4097>& lut,
                 QImage* image, const ParallelFor& parallel, GLuint into = 0) {
        if (w > maxSize || h > maxSize) {
            error = QString("%1x%2 is larger than the GPU's textures (%3)").arg(w).arg(h).arg(maxSize);
            return false;
        }
        Program* p = program(shader);
        if (!p) return false;
        gl->glUseProgram(p->program);
        for (std::size_t i = 0; i < p->textures.size(); ++i) {
            gl->glActiveTexture(GL_TEXTURE0 + GLenum(p->units[i]));
            gl->glBindTexture(p->targets[i], p->textures[i]);
        }
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        // The planes, written by `fill` straight into a mapped pixel buffer (no copy of our own;
        // the upload is then the GPU's).
        const std::size_t n = std::size_t(w) * std::size_t(h);
        const GLsizeiptr upBytes = GLsizeiptr(3 * n * sizeof(float));
        if (!upbo) gl->glGenBuffers(1, &upbo);
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, upbo);
        if (upboBytes != upBytes) {
            gl->glBufferData(GL_PIXEL_UNPACK_BUFFER, upBytes, nullptr, GL_STREAM_DRAW);
            upboBytes = upBytes;
        }
        auto* mappedIn = static_cast<float*>(gl->glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, upBytes, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT));
        if (!mappedIn) {
            gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            error = "could not map the upload buffer";
            return false;
        }
        fill(mappedIn, mappedIn + n, mappedIn + 2 * n);
        gl->glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
        // Reallocated when the size changes, else overwritten.
        const bool resize = w != planeW || h != planeH;
        for (int k = 0; k < 3; ++k) {
            if (!planes[k]) gl->glGenTextures(1, &planes[k]);
            gl->glActiveTexture(GL_TEXTURE0 + GLenum(k));
            gl->glBindTexture(GL_TEXTURE_2D, planes[k]);
            const void* offset = reinterpret_cast<const void*>(std::uintptr_t(k) * n * sizeof(float));
            if (resize) {
                params(gl);
                gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, w, h, 0, GL_RED, GL_FLOAT, offset);
            } else {
                gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_FLOAT, offset);
            }
        }
        gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);  // the lut below comes from memory
        planeW = w, planeH = h;
        gl->glActiveTexture(GL_TEXTURE3);
        if (!lutTex) {
            gl->glGenTextures(1, &lutTex);
            gl->glBindTexture(GL_TEXTURE_2D, lutTex);
            params(gl);
        }
        gl->glBindTexture(GL_TEXTURE_2D, lutTex);
        if (!lutValid || lutLoaded != lut) {
            gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 4097, 1, 0, GL_RED, GL_UNSIGNED_BYTE, lut.data());
            lutLoaded = lut;
            lutValid = true;
        }
        // The target.
        gl->glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        if (!into && (!target || w != targetW || h != targetH)) {
            if (!target) gl->glGenTextures(1, &target);
            gl->glActiveTexture(GL_TEXTURE0 + 15);
            gl->glBindTexture(GL_TEXTURE_2D, target);
            params(gl);
            gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            targetW = w, targetH = h;
        }
        gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, into ? into : target, 0);
        if (gl->glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            error = "the framebuffer is incomplete";
            return false;
        }
        gl->glViewport(0, 0, w, h);
        gl->glBindVertexArray(vao);
        gl->glDrawArrays(GL_TRIANGLES, 0, 3);
        if (!image) {
            gl->glFinish();  // complete before another context draws it
            const GLenum e = gl->glGetError();
            if (e != GL_NO_ERROR) {
                error = QString("OpenGL error 0x%1").arg(e, 0, 16);
                return false;
            }
            return true;
        }
        return readBack(w, h, *image, parallel);
    }

    // The bound framebuffer's w x h pixels into a new image (RGB32; the target's bytes are B G R A).
    bool readBack(int w, int h, QImage& image, const ParallelFor& parallel) {
        // Read back: row r of the planes is row r of the image (both top first).
        QImage out(w, h, QImage::Format_RGB32);
        gl->glPixelStorei(GL_PACK_ALIGNMENT, 4);
        gl->glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        // Through a pixel buffer (reading the target into it is the GPU's copy), then copied into
        // the image on the caller's threads: 1080p, the readback 11 -> 2.4 ms. Most of the 11
        // were the fresh image's page faults on this one thread.
        const GLsizeiptr bytes = GLsizeiptr(w) * h * 4;
        if (!pbo) gl->glGenBuffers(1, &pbo);
        gl->glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
        if (pboBytes < bytes) {
            if (bufferStorage) {
                // Immutable storage asked for in client (cached) memory, so the CPU reads it at
                // memory speed (8 MB in ~0.8 ms here).
                if (pboBytes) {
                    gl->glDeleteBuffers(1, &pbo);
                    gl->glGenBuffers(1, &pbo);
                    gl->glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
                }
                bufferStorage(GL_PIXEL_PACK_BUFFER, bytes, nullptr, kMapReadBit | kClientStorageBit);
            } else {
                gl->glBufferData(GL_PIXEL_PACK_BUFFER, bytes, nullptr, GL_STREAM_READ);
            }
            pboBytes = bytes;
        }
        gl->glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        if (const void* mapped = gl->glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT)) {
            const auto* src = static_cast<const std::uint8_t*>(mapped);
            // Copied in parallel bands when the caller gave threads: the image is fresh memory,
            // and its page faults (~4 ms at 1080p on one thread) spread over them.
            std::uint8_t* dst = out.bits();
            const std::size_t line = std::size_t(out.bytesPerLine()), row = std::size_t(w) * 4;
            auto band = [&](int k) {
                for (int y = k * 16; y < std::min(h, (k + 1) * 16); ++y) std::memcpy(dst + std::size_t(y) * line, src + std::size_t(y) * row, row);
            };
            const int bands = (h + 15) / 16;
            if (parallel) parallel(bands, band);
            else
                for (int k = 0; k < bands; ++k) band(k);
            gl->glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        } else {
            error = "could not map the pixel buffer";
            gl->glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            return false;
        }
        gl->glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        const GLenum e = gl->glGetError();
        if (e != GL_NO_ERROR) {
            error = QString("OpenGL error 0x%1").arg(e, 0, 16);
            return false;
        }
        image = std::move(out);
        return true;
    }

    // A w x h RGBA8 texture (0 on failure). `swapRB`: its red and blue are sampled swapped (the
    // converter writes B G R A, the bytes of a QImage).
    GLuint newTexture(int w, int h, const void* bgra, int rowLength, bool swapRB) {
        if (w > maxSize || h > maxSize) return 0;
        GLuint tex = 0;
        gl->glGenTextures(1, &tex);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glBindTexture(GL_TEXTURE_2D, tex);
        params(gl);
        if (swapRB) {
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
        }
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, rowLength);
        gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, bgra ? GL_BGRA : GL_RGBA, GL_UNSIGNED_BYTE, bgra);
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        gl->glBindTexture(GL_TEXTURE_2D, 0);
        if (gl->glGetError() != GL_NO_ERROR) {
            gl->glDeleteTextures(1, &tex);
            return 0;
        }
        return tex;
    }

    // Runs `job` on the worker and waits for it.
    template <class F>
    auto run(F&& job) {
        using R = decltype(job());
        std::packaged_task<R()> task(std::forward<F>(job));
        auto done = task.get_future();
        {
            std::lock_guard lock(mutex);
            jobs.emplace_back([&task] { task(); });
        }
        wake.notify_one();
        return done.get();
    }
};

GpuDisplay::GpuDisplay() : impl_(std::make_unique<Impl>()) {}

GpuDisplay::~GpuDisplay() {
    if (impl_->worker) {
        {
            std::lock_guard lock(impl_->mutex);
            impl_->quit = true;
        }
        impl_->wake.notify_one();
        impl_->worker->wait();
    }
}

void GpuDisplay::prepareApplication() {
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    QSurfaceFormat f = QSurfaceFormat::defaultFormat();
    f.setRenderableType(QSurfaceFormat::OpenGL);
    f.setVersion(4, 1);
    f.setProfile(QSurfaceFormat::CoreProfile);
    f.setSwapInterval(0);
    QSurfaceFormat::setDefaultFormat(f);
}

GpuTextureRef GpuDisplay::makeRef(unsigned id, int w, int h, bool swapped) {
    if (!id) return nullptr;
    Impl* impl = impl_.get();
    return GpuTextureRef(new GpuTexture{id, w, h, swapped}, [impl](const GpuTexture* t) {
        // On the GPU thread, without waiting; the instance lives until the application goes,
        // after the viewers (and their textures).
        const GLuint tid = t->id;
        delete t;
        std::lock_guard lock(gInstanceMutex);
        if (gInstance && gInstance->impl_.get() == impl) {
            {
                std::lock_guard q(impl->mutex);
                impl->jobs.emplace_back([impl, tid] { impl->gl->glDeleteTextures(1, &tid); });
            }
            impl->wake.notify_one();
        }
    });
}

GpuTextureRef GpuDisplay::upload(const QImage& image) {
    if (!impl_->shared || image.isNull() || image.format() != QImage::Format_RGB32) return nullptr;
    const unsigned id = impl_->run([&]() -> unsigned {
        // QImage RGB32 is B G R A in memory.
        const GLuint tex = impl_->newTexture(image.width(), image.height(), image.constBits(), int(image.bytesPerLine() / 4), false);
        if (tex) impl_->gl->glFinish();  // complete before another context draws it
        return tex;
    });
    return makeRef(id, image.width(), image.height(), false);
}

void GpuDisplay::setEnabled(bool on) { gEnabled = on; }
bool GpuDisplay::enabled() { return gEnabled; }

GpuDisplay* GpuDisplay::instance() {
    if (!gEnabled) return nullptr;
    std::lock_guard lock(gInstanceMutex);
    if (gTried) return gInstance;
    if (!qobject_cast<QGuiApplication*>(QCoreApplication::instance()) || QThread::currentThread() != QCoreApplication::instance()->thread())
        return nullptr;  // not the GUI thread: try again from there
    gTried = true;
    if (std::getenv("TC_NO_GPU")) {
        gReason = "TC_NO_GPU is set";
        return nullptr;
    }
    std::unique_ptr<GpuDisplay> d(new GpuDisplay());
    Impl& impl = *d->impl_;
    QSurfaceFormat format;
    format.setRenderableType(QSurfaceFormat::OpenGL);
    format.setVersion(4, 1);
    format.setProfile(QSurfaceFormat::CoreProfile);
    impl.surface.setFormat(format);
    impl.surface.create();
    if (!impl.surface.isValid()) {
        gReason = "no offscreen OpenGL surface";
        return nullptr;
    }
    auto ready = impl.ready.get_future();
    impl.worker = std::make_unique<Impl::Worker>(impl);
    impl.worker->start();
    if (!ready.get()) {
        gReason = impl.error;
        impl.worker->wait();
        impl.worker.reset();
        return nullptr;
    }
    gInstance = d.release();
    // Gone before the application (the surface and context are Qt objects).
    qAddPostRoutine([] {
        std::lock_guard l(gInstanceMutex);
        delete gInstance;
        gInstance = nullptr;
    });
    return gInstance;
}

bool GpuDisplay::convert(const color::Processor& transform, const float* r, const float* g, const float* b, int w, int h,
                         const std::array<std::uint8_t, 4097>& lut, QImage& image, const ParallelFor& parallel) {
    const std::size_t n = std::size_t(std::max(w, 0)) * std::size_t(std::max(h, 0));
    return convert(transform, w, h, [&](float* R, float* G, float* B) {
        std::memcpy(R, r, n * sizeof(float));
        std::memcpy(G, g, n * sizeof(float));
        std::memcpy(B, b, n * sizeof(float));
    }, lut, image, parallel);
}

bool GpuDisplay::convert(const color::Processor& transform, int w, int h, const Fill& fill, const std::array<std::uint8_t, 4097>& lut,
                         QImage& image, const ParallelFor& parallel) {
    if (w <= 0 || h <= 0) return false;
    const auto shader = transform.gpuShader();  // GLSL 4.0, made once per processor
    if (!shader) return false;
    return impl_->run([&] { return impl_->convert(*shader, w, h, fill, lut, &image, parallel); });
}

GpuTextureRef GpuDisplay::convertToTexture(const color::Processor& transform, int w, int h, const Fill& fill,
                                           const std::array<std::uint8_t, 4097>& lut) {
    if (w <= 0 || h <= 0 || !impl_->shared) return nullptr;
    const auto shader = transform.gpuShader();
    if (!shader) return nullptr;
    const unsigned id = impl_->run([&]() -> unsigned {
        const GLuint tex = impl_->newTexture(w, h, nullptr, 0, true);
        if (!tex) return 0;
        if (impl_->convert(*shader, w, h, fill, lut, nullptr, {}, tex)) return tex;
        impl_->gl->glDeleteTextures(1, &tex);
        return 0;
    });
    return makeRef(id, w, h, true);
}

bool GpuDisplay::download(const GpuTexture& texture, QImage& image, const ParallelFor& parallel) {
    return impl_->run([&] {
        QOpenGLExtraFunctions* gl = impl_->gl;
        gl->glBindFramebuffer(GL_FRAMEBUFFER, impl_->fbo);
        gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture.id, 0);
        if (gl->glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            impl_->error = "the framebuffer is incomplete";
            return false;
        }
        // Its bytes: B G R A from the converter (swapped), R G B A from an upload.
        QImage out;
        if (!impl_->readBack(texture.width, texture.height, out, parallel)) return false;
        if (!texture.swapped) out = std::move(out).rgbSwapped();
        image = std::move(out);
        return true;
    });
}

QString GpuDisplay::unavailableReason() {
    if (!gEnabled) return "turned off";
    std::lock_guard lock(gInstanceMutex);
    return gReason;
}

QString GpuDisplay::renderer() const { return impl_->renderer; }
QString GpuDisplay::lastError() const {
    return impl_->run([this] { return impl_->error; });
}

}  // namespace tc::app
