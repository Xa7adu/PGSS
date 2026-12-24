/*
 * VKGraphics.hpp
 *
 *  Public interface of the Vulkan rendering half of the PGSS engine.
 *
 *  Everything that can appear on the screen is a Sprite:
 *
 *      SpriteBase
 *         |
 *         +-- Sprite2D     a quad built from a texture rectangle or from text
 *         |                rendered with FreeType, projected orthogonally onto
 *         |                the window (its (x, y) is a position in window
 *         |                pixels).  Only Sprite3D stands an object in the 3D
 *         |                world.
 *         +-- Sprite3D     a billboard or a glTF model in the 3D world that can
 *                          be spun (HorizRotate), tilted (VertRotate), scaled
 *                          (ZoomX/Y, DepthScaler), pushed along the view axis
 *                          (ZoomZ), and turned to face the viewer or pinned to
 *                          the world (Face; auto = pictures face, models fixed).
 *
 *  There are exactly two rendering pipelines:
 *
 *      PIPELINE_3D    depth testing and depth writing are enabled, the view
 *                     and the perspective projection matrix of the Camera are
 *                     used.  Sprites are drawn back to front.
 *      PIPELINE_ORTHO depth testing and depth writing are disabled, an
 *                     orthographic projection maps window pixels straight
 *                     onto the frame buffer - (0, 0) is the top left pixel,
 *                     y grows downwards, and no sprite is ever clipped away
 *                     by its z, which there is only a drawing order key.
 *
 *  The 3D family is submitted first, the orthographic family last.  Because
 *  the orthographic sprites never touch the depth buffer and are always
 *  blended over whatever is already in the frame buffer, they are guaranteed
 *  to stay in front of everything the 3D pipeline drew, no matter where the
 *  camera is - which is exactly what the engine is asked to guarantee.
 *
 *  Each pipeline is instantiated once per blend mode (regular / add /
 *  subtract), so the engine holds 2 * 3 pipeline objects.  They only differ
 *  in their fixed blend state, everything else (shaders, vertex input, the
 *  pipeline layout with the uniform buffer and the sampler, the dynamic
 *  viewport and scissor) is shared.
 *
 *  Created on: 2016-10-30
 *      Author: AClarkson
 */

#ifndef VKGRAPHICS_HPP_
#define VKGRAPHICS_HPP_

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#define VULKAN_HPP_NO_CONSTRUCTORS
/* No macro makes a vk::raii call swallow VK_ERROR_OUT_OF_DATE_KHR.  The generated
 * wrappers for acquireNextImage and presentKHR accept eSuccess / eTimeout /
 * eNotReady / eSuboptimalKHR and throw vk::OutOfDateKHRError for everything else,
 * which includes eErrorOutOfDateKHR, so an out-of-date answer arrives as an
 * exception here; VKGraphics catches that exception *and* tests the result codes
 * it does get back (eErrorOutOfDateKHR from a plain vkAcquireNextImageKHR is a
 * legal answer on some loaders), so both shapes are covered. */
#include <vulkan/vulkan_raii.hpp>

/* We only use Vulkan, so GLFW must not pull in the (here not installed)
 * desktop OpenGL headers. */
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#define GLM_FORCE_RADIANS
#define GLM_FORCE_DEPTH_ZERO_TO_ONE
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "PGSSEnums.h"

namespace PGSS {

class Bitmap;
class Movie;

/* ------------------------------------------------------------------------ */
/* Indices of the two pipelines                                             */
/* ------------------------------------------------------------------------ */
enum PGPipelineID {
    PG_PIPELINE_3D = 0,     // perspective, depth tested
    PG_PIPELINE_ORTHO = 1,  // orthographic window projection, no depth
    PG_PIPELINE_COUNT = 2
};

/* A camera: position plus yaw / pitch (radians) plus the perspective frustum.
 * Right handed system, +Y up, the view direction at yaw = pitch = 0 is -Z,
 * positive yaw turns to the right, positive pitch looks up (matching
 * glm::lookAt with the basis computed by Camera::Basis). */
struct Camera {
    glm::vec3 position;
    float yaw;
    float pitch;
    float fov;        // vertical field of view in radians
    float nearPlane;
    float farPlane;

    Camera()
        : position(0.0f, 0.0f, 8.0f), yaw(0.0f), pitch(0.0f),
          fov(PG_CAMERA_FOV_DEFAULT), nearPlane(PG_CAMERA_NEAR_DEFAULT),
          farPlane(PG_CAMERA_FAR_DEFAULT) {}

    /* Orthonormal basis of the camera: right (+X of the view space), up
     * (+Y) and forward (the direction looked at, -Z of the view space). */
    void Basis(glm::vec3 &right, glm::vec3 &up, glm::vec3 &forward) const;
    /* Matrix that moves world space into view space. */
    glm::mat4 ViewMatrix() const;
    /* Perspective projection for a `width` x `height` viewport; maps depth
     * into [0, 1] because GLM_FORCE_DEPTH_ZERO_TO_ONE is set. */
    glm::mat4 ProjMatrix(int width, int height) const;
};

/* ------------------------------------------------------------------------ */
/* Per vertex data.  Positions are stored in world space for the 3D pipeline
 * and in window pixels for the orthographic one; the projection matrices in
 * the uniform buffer turn them into clip space coordinates. */
/* ------------------------------------------------------------------------ */
struct Vertex {
    glm::vec3 pos;
    glm::vec3 colorShift;  // x: hue rotation in radians,
                           // y: brightness shift -1..1,
                           // z: opacity 0..1
    glm::vec2 texCoord;

    static vk::VertexInputBindingDescription getBindingDescription();
    static std::array<vk::VertexInputAttributeDescription, 3> getAttributeDescriptions();
    bool operator==(const Vertex &other) const;
};

/* Per pipeline uniform buffer.  Two of these are written every frame: one for
 * the 3D pipeline (view + perspective projection) and one for the orthographic
 * pipeline (identity view + pixel projection).  They live side by side in one
 * buffer and the two descriptor sets point at different offsets, which is why
 * the original code spoke of "two sets of buffers". */
struct UniformBufferObject {
    glm::mat4 view;
    glm::mat4 proj;
    glm::vec4 globals;  // x: global brightness 0..1, rest unused
};

/* A texture: image + its memory + a view, plus the size in pixels.
 *
 * The members are declared memory, image, view on purpose.  Nothing in the
 * engine destroys a texture by hand; a texture dies when the GPUTexture object
 * itself goes away - when it is dropped from the release queue, when a sprite is
 * deleted, or when another texture is swapped into the sprite's slot (the handle
 * that a move assignment takes over lands in the temporary and dies with it).
 * All three of those paths release the members in the *reverse* order of their
 * declaration, so the declaration order has to be the reverse of the order
 * Vulkan wants the objects released in: the view must go before the image it
 * looks at, and the image before the memory bound to it
 * (VUID-vkFreeMemory-memoryObjectBound00929: an object has to be destroyed
 * before the memory bound to it is freed). */
struct GPUTexture {
    vk::raii::DeviceMemory   memory{nullptr};
    vk::raii::Image          image{nullptr};
    vk::raii::ImageView      view{nullptr};
    int width = 0;
    int height = 0;

    bool valid() const { return static_cast<vk::ImageView>(view) != nullptr; }
};

class VKGraphics;  // declared below, friend of every sprite

/* ------------------------------------------------------------------------ */
/* SpriteBase: what every displayed object carries                          */
/* ------------------------------------------------------------------------ */
class SpriteBase {
    friend class VKGraphics;
    friend class Movie;

protected:
    /* Common members.  They are protected rather than private because the two
     * concrete sprite classes read and write them in their Update(). */
    float x, y, z;
    int blend;              // PGBlendTypeID
    float hue;              // radians
    float opacity;          // 0.0 .. 1.0
    float brightShift;      // -1.0 .. 1.0, per sprite brightness
    std::string texturePath;  // texture file name, or the text to display
    bool isText;              // true when texturePath holds text
    bool needUpdate;          // vertices have to be rebuilt before the next frame

    /* Vulkan object holders for the texture of this sprite. */
    GPUTexture texture;
    int texWidth, texHeight;  // texture size in pixels

    /* Vertex data of this sprite and its position in the frame vertex buffer.
     * A sprite showing one picture has exactly four entries in the order top
     * left, top right, bottom right, bottom left; a glTF model has its corners
     * instead, grouped into the draw groups above.  `baseVertex` is where the
     * vertices sit in the frame's vertex buffer, counted in *vertices*, which
     * is what the draw call adds to the vertex index (-1 = "nothing to draw"). */
    std::vector<Vertex>   vertices;
    int                   baseVertex;
    glm::mat4             modelMatrix;  // kept for debugging/tools only

    /* View space depth used to sort the 3D family back to front. */
    float                 viewDepth;

    /* Registry handle handed to the scripts and back pointer to the engine. */
    int                   handle;
    VKGraphics            *engine;

protected:
    explicit SpriteBase(VKGraphics *owner);
    SpriteBase(const SpriteBase &s);

    /* Engine services used by the concrete sprites. */
    int  LoadPicture(const char *path, Bitmap &bitmap);            // decode via FFmpeg
    int  LoadText(const char *text, Bitmap &bitmap);               // render via FreeType
    int  CreateTextureFromBitmap(const Bitmap &bitmap);            // new texture, old one retired
    void ReleaseTexture();                                         // retire the current texture
    /* Reload whatever texturePath points at (picture file, or text to draw). */
    int  ReloadTexture();

public:
    const std::vector<Vertex> &GetVertices() const { return vertices; }
    /* The four indices a single quad reuses, uploaded to the shared index
     * buffer once.  A rectangle is two triangles sharing an edge, so four
     * vertices and six indices are enough for it; model corners are drawn
     * without indices instead, one triangle after the next. */
    static const std::vector<uint16_t> &SharedIndices();
    const glm::mat4 &GetModelMatrix() const { return modelMatrix; }
    const GPUTexture &GetTexture() const { return texture; }
    int GetHandle() const { return handle; }
    /* Which pipeline draws this sprite is a property of the concrete class,
     * not a knob set at construction time: Sprite2D answers IsOrtho() with
     * true, Sprite3D answers Is3D() with true.  They are virtual so the
     * engine's users - operator<, the draw list, the pipeline pickers and the
     * PG_SPRITE_ISORTHO query - can ask through a SpriteBase pointer and get
     * the answer of the class the sprite was actually made from. */
    virtual bool IsOrtho() const;
    virtual bool Is3D() const;

    virtual ~SpriteBase();

    /* Recompute vertices / model matrix.  Called by the engine for every
     * sprite that was marked dirty since the previous frame. */
    virtual void Update() {}

    virtual float GetFloat(int req_id);
    virtual int GetInt(int req_id);
    virtual std::pair<const char *, int> GetStrInt(int req_id);
    virtual int SetFloat(int req_id, float value);
    virtual int SetInt(int req_id, int value);
    virtual int SetStrInt(int req_id, std::pair<const char *, int> value);

    /* Drawing order: the whole 3D family first (so that the orthographic
     * family can be blended over it), then the sprite attribute z. */
    bool operator<(const SpriteBase &other) const;

    /* One draw group is one run of this sprite's vertices that shares one
     * texture, which is also what one descriptor set and one draw call serve.
     * A sprite holding a single picture is one group that goes through the
     * shared index buffer; a glTF model is one group per picture in its scene,
     * each a triangle soup — winding order is no concern here because the
     * engine culls no triangle anywhere.  rebuildDescriptors() asks for the
     * groups and recordCommandBuffer() draws them; the engine is already a
     * friend of this class for everything else it touches. */
    struct DrawGroup {
        vk::ImageView textureView;   // empty: draw against the default texture
        int firstVertex;             // where the run starts in vertices
        int vertexCount;
        bool indexed;                // true: draw through SharedIndices()
    };
    virtual const std::vector<DrawGroup> &DrawGroups() const;

protected:
    /* Filled in by DrawGroups(); scratch for the engine's frame loop. */
    mutable std::vector<DrawGroup> drawGroups;

    /* Shared implementation helpers for the attribute ids. */
    void MarkDirty() { needUpdate = true; }
};

/* ------------------------------------------------------------------------ */
/* Sprite2D: a textured quad, always drawn by the orthographic pipeline       */
/* ------------------------------------------------------------------------ */
class Sprite2D : public SpriteBase {
    friend class VKGraphics;
    friend class Movie;

private:
    /* Convention: (x, y) is the TOP-LEFT corner of the sprite.  x grows to the
     * right, y grows down and the unit is one window pixel; z is only a sort
     * key. */
    int ox, oy, ow, oh;   // source rectangle inside the texture, in texels
    float zoomX, zoomY;   // a negative zoom mirrors the texture
    /* Which of the four sides a script actually named.  A side it did not name is
     * not a number the engine keeps: it follows the texture the sprite is holding,
     * so OX on its own means "from that column to the right edge", OH on its own
     * means "that many rows from the top", and writing 0 to any of the four hands
     * that side back to the texture.  GetSourceRect() is the only place that does
     * the arithmetic, so the rectangle a script reads back and the rectangle the
     * frame is drawn from cannot disagree. */
    enum SourceSide : int {
        SRC_X = 1, SRC_Y = 2, SRC_W = 4, SRC_H = 8 };
    int sourceSides = 0;

    /* Remember (or hand back to the texture) which side a script just wrote. */
    void rememberSide(SourceSide side, int value) {
        if (value == 0) {
            sourceSides &= ~static_cast<int>(side);
        } else {
            sourceSides |= static_cast<int>(side);
        }
    }

protected:
    explicit Sprite2D(VKGraphics *owner);
    Sprite2D(const Sprite2D &s);
    virtual ~Sprite2D();

public:
    virtual bool IsOrtho() const { return true; }
    virtual bool Is3D() const { return false; }

    /* (re)load the texture from a picture file or from rendered text. */
    int LoadBitmap(const char *new_path, bool is_text);

    /* The rectangle this sprite is showing, in texels: the sides a script named,
     * clamped inside the texture, and the sides it left alone filled in from it.
     * All zero when the sprite has no texture to show. */
    void GetSourceRect(int &outX, int &outY, int &outW, int &outH) const;

    virtual void Update();
    virtual float GetFloat(int req_id);
    virtual int GetInt(int req_id);
    virtual std::pair<const char *, int> GetStrInt(int req_id);
    virtual int SetFloat(int req_id, float value);
    virtual int SetInt(int req_id, int value);
    virtual int SetStrInt(int req_id, std::pair<const char *, int> value);
};

/* ------------------------------------------------------------------------ */
/* Sprite3D: a billboard or a glTF model inside the 3D world                 */
/* ------------------------------------------------------------------------ */
class Sprite3D : public SpriteBase {
    friend class VKGraphics;
    friend class Movie;

private:
    /* Convention: (x, y, z) is the BOTTOM-CENTRE of the object, measured in
     * world units; one texel of the texture is PG_SPRITE3D_UNIT units. */
    float horizRotate, vertRotate;  // radians
    float depthScaler;              // extra size multiplier
    float zoomX, zoomY, zoomZ;      // a negative zoom mirrors the texture

    /* What LoadBitmap() makes the sprite when the path names a model file:
     * `mesh` holds every corner flattened into model space around the pivot
     * (bounding box centre in x, bottom in y, bounding box centre in z), which
     * is what the sprite's (x, y, z) places, and `runs` records the corners
     * that share one picture so each can be drawn as a triangle soup.  The
     * pictures themselves live in `pendingTextures` until the first Update()
     * uploads them, which is also how a copied sprite ends up with textures
     * of its own instead of sharing the original's. */
    struct MeshCorner { glm::vec3 position; glm::vec2 texCoord; };
    struct MeshRun    { int firstVertex; int vertexCount; int textureIndex; };
    std::vector<MeshCorner> mesh;
    std::vector<MeshRun>    runs;
    std::vector<Bitmap>     pendingTextures;
    std::vector<GPUTexture> modelTextures;    // one per run, uploaded lazily
    glm::vec3               modelMin, modelMax;   // bounding box, model space
    int                     modelTriangles;
    bool                    hasModel;         // true: Update() builds a mesh

    /* Which way the sprite turns: a PGFaceTypeID.  PG_FACE_AUTO (the default, and
     * what every sprite built before PGSS 2.3 carries) leaves the choice to the
     * mode - a picture is a camera-facing billboard, a model stays fixed in the
     * world, exactly as PGSS 2.2 drew them - while PG_FACE_CAMERA and PG_FACE_WORLD
     * pin either mode either way.  faceCamera() is the answer the two Update()
     * branches actually act on: it folds the auto case together with hasModel so
     * the drawing code only ever asks one yes/no question. */
    int                     faceMode;

    /* The basis the corners are laid out in: the camera's own (right, up, away)
     * frame when the sprite faces the viewer, the world's (X, Y, -Z) frame when
     * it stands fixed - the same frame the default camera looks through, so a
     * fixed billboard is identical to a billboard seen straight on (its default
     * look) and only diverges as the camera moves. */
    bool faceCamera() const {
        if (faceMode == PG_FACE_CAMERA) return true;
        if (faceMode == PG_FACE_WORLD)  return false;
        return !hasModel;  // PG_FACE_AUTO: pictures face the viewer, models do not
    }
    void facingBasis(glm::vec3 &right, glm::vec3 &up, glm::vec3 &forward) const;

protected:
    explicit Sprite3D(VKGraphics *owner);
    Sprite3D(const Sprite3D &s);
    virtual ~Sprite3D();

    /* Load a .gltf/.glb through GLTF::LoadModel and flatten it into the
     * members above; ClearModel() drops everything the mesh needs, including
     * the GPU textures that UpdateModel() uploads; UpdateModel() is the
     * Update() of the model branch. */
    int  LoadGLTF(const char *path);
    void ClearModel();
    void UpdateModel();

public:
    virtual bool IsOrtho() const { return false; }
    virtual bool Is3D() const { return true; }

    int LoadBitmap(const char *new_path, bool is_text);

    virtual void Update();
    virtual float GetFloat(int req_id);
    virtual int GetInt(int req_id);
    virtual std::pair<const char *, int> GetStrInt(int req_id);
    virtual int SetFloat(int req_id, float value);
    virtual int SetInt(int req_id, int value);
    virtual int SetStrInt(int req_id, std::pair<const char *, int> value);

    /* A model draws one triangle-soup run per picture in the scene; a
     * billboard draws its plain single quad. */
    virtual const std::vector<DrawGroup> &DrawGroups() const;
};

/* ------------------------------------------------------------------------ */
/* Engine configuration                                                     */
/* ------------------------------------------------------------------------ */
struct EngineOptions {
    int width = PG_WINDOW_WIDTH;      // requested window size
    int height = PG_WINDOW_HEIGHT;
    std::string title = "PGSS";
    bool hiddenWindow = false;        // create the window without showing it
    bool noAudio = false;             // do not touch the sound system at all
    bool validation = true;           // use the validation layer when present
    int fpsLimit = 60;                // 0 removes the cap
    int maxFrames = 0;                // stop after this many rendered frames (0 = forever)
    std::string screenshotPath;       // when not empty, write a PNG at the frame below
    int screenshotFrame = -1;         // -1 = grab the last rendered frame
};

/* ------------------------------------------------------------------------ */
/* VKGraphics: the engine singleton                                         */
/* ------------------------------------------------------------------------ */
class VKGraphics {
private:
    VKGraphics();

    /* ---- objects owned by the engine ----------------------------------- */
    /* vulkan core.  Note that vk::raii handles have no default constructor;
     * they are initialised from nullptr and are assigned by the create calls. */
    vk::raii::Context             context;
    vk::raii::Instance            instance{nullptr};
    vk::raii::DebugUtilsMessengerEXT debugMessenger{nullptr};
    vk::raii::SurfaceKHR          surface{nullptr};
    vk::raii::PhysicalDevice      physicalDevice{nullptr};
    vk::raii::Device              device{nullptr};
    vk::raii::Queue               queue{nullptr};
    uint32_t                      queueIndex = 0;
    bool                          validationEnabled = false;
    /* The largest texture this device can hold, on a side: what it reported for
     * maxImageDimension2D, lowered by PGSS_MAX_TEXTURE when that asks for less
     * (a knob for tests, so that the path a driver takes when it refuses a
     * texture can be walked without asking a real driver to refuse one). */
    uint32_t                      maxTextureSize = 8192;

    /* window */
    GLFWwindow                    *window = nullptr;
    EngineOptions                 options;
    bool                          initialized = false;
    bool                          framebufferResized = false;
    /* How many times in a row a present answered "suboptimal" and was answered by
     * rebuilding the swapchain.  A number of its own, and not just another look at
     * framebufferResized, because the two have to be treated differently: a window
     * that got a new size is fixed by a rebuild, while a presentation engine that
     * simply prefers something else is not, and rebuilding once per frame forever
     * is the most expensive thing this engine does.  The limit, and the reasoning
     * for it, are at the present in VKGraphics::SubmitFrame(). */
    int                           suboptimalPresents = 0;
    /* PGSS_FORCE_SUBOPTIMAL=N: report the next N presents as suboptimal whatever
     * the driver actually said.  No driver on this machine has ever answered a
     * present "suboptimal" - the reply belongs to compositors that prefer a
     * different transformation from the one this engine asks for - so without a
     * way to ask for the answer, the policy that answers it twice could only be
     * read, never run.  A test knob, in the same spirit as PGSS_MAX_TEXTURE: an
     * unset or unparsable value means no pretending. */
    int                           forcedSuboptimalPresents = 0;
    /* Cursor position as reported by GLFW, in window coordinates (a HiDPI window
     * can be smaller in pixels than the frame buffer it presents). */
    double                        pointerX = 0.0;
    double                        pointerY = 0.0;

    /* swapchain and the depth buffer that belongs to it */
    vk::raii::SwapchainKHR        swapChain{nullptr};
    /* Handles owned by the swapchain: they are valid until the swapchain is
     * destroyed and must not be destroyed one by one. */
    std::vector<vk::Image>        swapChainImages;
    vk::SurfaceFormatKHR          swapChainSurfaceFormat = {};  // pixel format + colour space
    /* The format every texture of this run is created in.  It is paired with the
     * colour attachment in createSwapChain(): a texture has to be sampled into the
     * same colour space the frame buffer stores, or every sprite comes out of the
     * window the wrong brightness (see createSwapChain for the two cases). */
    vk::Format                    textureFormat = vk::Format::eR8G8B8A8Srgb;
    vk::Extent2D                  swapChainExtent{0, 0};
    std::vector<vk::raii::ImageView> swapChainImageViews;
    vk::raii::Image               depthImage{nullptr};
    vk::raii::DeviceMemory        depthImageMemory{nullptr};
    vk::raii::ImageView           depthImageView{nullptr};
    vk::Format                    depthFormat = vk::Format::eUndefined;

    /* shaders, pipelines and their layout (2 pipelines * 3 blend modes) */
    vk::raii::ShaderModule        vertexModule{nullptr};
    vk::raii::ShaderModule        fragmentModule{nullptr};
    vk::raii::PipelineLayout      pipelineLayout{nullptr};
    vk::raii::DescriptorSetLayout descriptorSetLayout{nullptr};
    std::vector<vk::raii::Pipeline> pipelines;   // [PG_PIPELINE_*][PG_BLEND_*]

    /* geometry: the corner order is identical for every sprite, so one shared
     * index buffer drives all draws; the vertex buffer is host visible and
     * mapped, and rebuilt every frame.  It exists once per frame slot so that
     * refilling a slot never touches the buffer the other slot is drawing. */
    vk::raii::Buffer              vertexBuffers[PG_MAX_FRAMES_IN_FLIGHT] = { { nullptr }, { nullptr } };
    vk::raii::DeviceMemory        vertexBuffersMemory[PG_MAX_FRAMES_IN_FLIGHT] = { { nullptr }, { nullptr } };
    void                          *vertexBuffersMapped[PG_MAX_FRAMES_IN_FLIGHT] = {};
    size_t                        vertexCapacityBytes[PG_MAX_FRAMES_IN_FLIGHT] = {};
    vk::raii::Buffer              indexBuffer{nullptr};
    vk::raii::DeviceMemory        indexBufferMemory{nullptr};

    /* uniform buffers: two UniformBufferObject per frame in flight */
    vk::raii::Buffer              uniformBuffers[PG_MAX_FRAMES_IN_FLIGHT] = { { nullptr }, { nullptr } };
    vk::raii::DeviceMemory        uniformBuffersMemory[PG_MAX_FRAMES_IN_FLIGHT] = { { nullptr }, { nullptr } };
    void                          *uniformBuffersMapped[PG_MAX_FRAMES_IN_FLIGHT] = {};
    vk::DeviceSize                uboSliceSize = 0;   // aligned size of one UniformBufferObject
    vk::DeviceSize                uboAlignment = 16;

    /* One sampler for every texture (they are addressed the same way), and one
     * descriptor pool per frame slot: the descriptor sets of a slot are freed and
     * rebuilt every frame, which is safe once that slot's fence has passed and
     * avoids any per sprite lifetime bookkeeping. */
    vk::raii::Sampler             textureSampler{nullptr};
    std::vector<vk::raii::DescriptorPool> descriptorPools;   // one pool per frame slot
    size_t                        descriptorCapacity = 0;
    std::vector<vk::raii::DescriptorSet> slotDescriptorSets[PG_MAX_FRAMES_IN_FLIGHT];

    /* 1x1 white texture used by sprites that have no bitmap yet */
    GPUTexture                    defaultTexture;

    /* ---- texture upload ---------------------------------------------------
     * A bitmap reaches the GPU through a host visible buffer: the texels are
     * copied into it, one command buffer turns the new image into a transfer
     * destination, copies them in and turns the image into a texture the shaders
     * may read, and that command buffer goes on the queue with a fence of its own.
     * Nothing waits for the GPU on the way (it used to wait for the whole device
     * after each of three submits, which stalled everything once per texture): the
     * queue runs what it is given in the order it is given, and a frame is always
     * submitted after the uploads its script did between frames, so the copy is in
     * place before anything samples it.  The staging buffer is the one thing that
     * has to be watched - the next upload would overwrite texels that are still on
     * their way in - so uploads alternate between two of them, and reusing one
     * waits the fence of the upload that used it before, which two uploads' worth
     * of queue work has long since signalled.
     *
     * The arrays are spelled out element by element because a vk::raii handle has
     * no default constructor (it is "empty" by being constructed from nullptr). */
    vk::raii::Buffer              uploadStaging[PG_MAX_FRAMES_IN_FLIGHT] = { { nullptr }, { nullptr } };
    vk::raii::DeviceMemory        uploadStagingMemory[PG_MAX_FRAMES_IN_FLIGHT] = { { nullptr }, { nullptr } };
    void *                        uploadStagingMapped[PG_MAX_FRAMES_IN_FLIGHT] = { nullptr, nullptr };
    vk::DeviceSize                uploadStagingCapacity[PG_MAX_FRAMES_IN_FLIGHT] = { 0, 0 };
    vk::raii::Fence               uploadFences[PG_MAX_FRAMES_IN_FLIGHT] = { { nullptr }, { nullptr } };
    bool                          uploadPending[PG_MAX_FRAMES_IN_FLIGHT] = { false, false };
    uint32_t                      uploadSlot = 0;
    /* The command buffer of an upload lives as long as its fence is unwaited.
     * Destroying one that is still executing is forbidden
     * (VUID-vkFreeCommandBuffers-pCommandBuffers-00047), and a one time submit is
     * still executing until its fence has signalled, so an upload's command buffer
     * is parked here - beside the staging buffer it reads and the fence that says
     * when both are free again - and dropped when that fence has been waited for. */
    vk::raii::CommandBuffer       uploadCommands[PG_MAX_FRAMES_IN_FLIGHT] = { { nullptr }, { nullptr } };

    /* frame synchronisation */
    std::vector<vk::raii::Semaphore> renderFinishedSemaphores;  // by image index
    std::vector<vk::raii::Semaphore> presentCompleteSemaphores; // by frame index
    std::vector<vk::raii::Fence>     inFlightFences;            // by frame index
    /* Fence handed to every acquireNextImage.  An acquire that runs out of time
     * while the window has no image to give is not over: the request stays
     * outstanding, and the semaphore it has not signalled yet is still in use, so
     * it cannot simply be asked again (VUID-vkAcquireNextImageKHR-semaphore-01779
     * says exactly that).  A fence, unlike a semaphore, can be waited for from the
     * host, so this one is what NewFrame() waits on while it lets the window
     * system change - and after an acquire that did succeed it is what says the
     * presentation engine has really let go of the image.  NewFrame() is the only
     * place that leaves an acquire outstanding (it ends the run instead), and
     * releaseVulkanObjects() destroys the swapchain before this fence so that such
     * a request is completed - and the fence free - before it is destroyed. */
    vk::raii::Fence                  acquireFence{nullptr};
    /* true while an acquireNextImage is still outstanding - asked for, not answered
     * with a result we have taken delivery of.  An acquire that ran out of its
     * timeout is the only way that happens, and it is the only case in which the
     * fence and the semaphore it was going to signal are still in use when the frame
     * loop ends: releaseVulkanObjects() has to wait the request out (which the
     * destruction of the swapchain does) before it may destroy either, while an
     * ordinary run has already waited its acquire and may destroy both at once. */
    bool                             acquireOutstanding = false;
    std::vector<vk::raii::CommandBuffer> commandBuffers;
    vk::raii::CommandPool         commandPool{nullptr};
    uint32_t                      frameIndex = 0;
    uint32_t                      imageIndex = 0;
    bool                          frameOpen = false;

    /* textures whose destruction must wait until the frame that samples them
     * has finished; drained at the start of that frame slot */
    std::vector<std::vector<GPUTexture> > retiredTextures;

    /* ---- screenshot read back from the swapchain image ------------------
     * A grab is a copy of a swapchain image into readbackBuffer, recorded in the
     * command buffer of the frame being grabbed.  When that frame is submitted
     * the buffer is *moved* into captureBuffer/captureMemory, because from that
     * moment on it holds the pixels of a frame that is still running on the GPU:
     * it stays there - untouched by a window resize, by the swapchain rebuild
     * that follows it, and by the next grab (which is given a buffer of its own,
     * sized for the size the window has *now*) - until finishCapture() has copied
     * the bytes out.  The extent and the pixel format travel with it for the same
     * reason: by the time the pixels are readable the swapchain may have been
     * rebuilt at another size, and the format it picked may differ, which would
     * make a screenshot grab the wrong rectangle and swap red and blue by
     * mistake. */
    vk::raii::Buffer              readbackBuffer{nullptr};   // staging for a grab not submitted yet
    vk::raii::DeviceMemory        readbackMemory{nullptr};
    size_t                        readbackCapacity = 0;      // its size in bytes
    vk::raii::Buffer              captureBuffer{nullptr};    // staging owned by a submitted grab
    vk::raii::DeviceMemory        captureMemory{nullptr};
    uint32_t                      captureWidth = 0;          // extent the grab was recorded for
    uint32_t                      captureHeight = 0;
    vk::Format                    captureFormat = vk::Format::eUndefined;   // its frame buffer format
    bool                          captureNextFrame = false;   // grab this frame
    bool                          captureSubmitted = false;   // grab queued, not read back yet
    bool                          captureWritten = false;     // a PNG has been written
    uint32_t                      captureFrameSlot = 0;
    std::string                   capturePath;                // where the PNG goes

    /* ---- scene content ------------------------------------------------- */
    std::vector<std::unique_ptr<SpriteBase> > spriteList;       // owns everything
    std::unordered_map<int, SpriteBase *>     spriteIndex;      // handle -> sprite
    std::vector<SpriteBase *>                 drawList;         // sorted, per frame
    /* One descriptor set and one draw call go together per DRAW GROUP, not per
     * sprite: rebuildDescriptors() fills this from every sprite's
     * DrawGroups(), and recordCommandBuffer() consumes it in order.  The
     * group is copied by value; the view it holds stays valid because the
     * texture behind it belongs to the sprite, which outlives the frame. */
    std::vector<std::pair<SpriteBase *, SpriteBase::DrawGroup> > frameGroups;
    int                                       nextHandle = 1;
    float                                     globalBrightness = 1.0f;
    Camera                                    camera;
    bool                                      cameraDirty = true;
    std::unique_ptr<Movie>                    movie;

    /* ---- bookkeeping --------------------------------------------------- */
    double                                    startTime = 0.0;   // seconds
    double                                    lastFrameTime = 0.0;
    double                                    frameCounter = 0;  // rendered frames
    double                                    fpsAverage = 0.0;
    std::map<int, int>                        keyTriggers;       // engine key -> presses since last read
    std::map<int, int>                        keyStates;         // engine key -> held
    bool                                      quitRequested = false;  // set by RequestQuit()
    /* A Vulkan call this frame could not recover from - a submit that was
     * refused, a swapchain that could not be rebuilt, a fence that would not
     * wait.  The frame loop stops on such a fault on its own, through
     * ShouldQuit(), because drawing another frame would wait on synchronisation
     * objects that nothing is going to signal any more. */
    bool                                      renderFault = false;

    std::vector<const char *> requiredInstanceExtensions() const;
    std::vector<const char *> requiredDeviceExtensions() const;

public:
    /* singleton */
    VKGraphics(const VKGraphics &) = delete;
    VKGraphics &operator=(const VKGraphics &) = delete;
    ~VKGraphics();
    static VKGraphics &GetInstance();

    /* ---- life cycle ---------------------------------------------------- */
    /* PG_ERR_OK on success. */
    int  Init(const EngineOptions &opts);
    void Shutdown();
    bool IsReady() const { return initialized; }

    /* ---- frame loop, driven by PGSSPlayer through PGSS.cpp ------------- */
    void PumpEvents();                    // event pump, respecting options.fpsLimit
    bool ShouldQuit() const;             // closed, RequestQuit(), a fault, the frame limit
    /* Prepares one frame: waits for the fence of this frame slot, acquires the
     * image to draw into, ticks the movie and the sound effects, refreshes the
     * uniform buffers, rebuilds the sorted draw list, uploads the vertices and
     * allocates the descriptor sets.  A screenshot is grabbed first when the
     * configuration asks for one on the last frame.
     *
     * A window that has no image to give right now - iconified, unmapped - does
     * not fail the frame: NewFrame waits for the window system (which wakes it on
     * a close, a restore or a resize) and asks again, so an iconified window
     * pauses the game instead of ending it.  false therefore means the frame is
     * the last one: the window is gone, or a Vulkan call could not be recovered
     * from, which is also what makes ShouldQuit() answer yes.  Nothing may be
     * drawn after a fault; the loop leaves, and Shutdown() still writes a
     * screenshot the run owes. */
    bool NewFrame();
    void SubmitFrame();                   // record, submit, present, grab screenshots
                                          // a submit that is refused is a fault
    double GetTime() const;               // seconds since Init()
    float  GetFPS() const { return static_cast<float>(fpsAverage); }
    double GetFrameCount() const { return frameCounter; }

    /* ---- sprites ------------------------------------------------------- */
    /* The class decides the pipeline: a 2D sprite is drawn orthographically,
     * a 3D sprite through the 3D pipeline.  Returns nullptr when the engine
     * is down. */
    SpriteBase *GenSprite(bool is_3d);
    Sprite2D   *GenSprite2D();
    Sprite3D   *GenSprite3D();
    int         DelSprite(int handle);
    int         ClearSprite();
    SpriteBase *FindSprite(int handle) const;
    size_t      SpriteCount() const { return spriteList.size(); }

    /* ---- devices ------------------------------------------------------- */
    float GetGlobalBrightness() const { return globalBrightness; }
    int   SetGlobalBrightness(float value);
    const Camera &GetCamera() const { return camera; }
    int   SetCameraValue(int req_id, float value);
    int   GetCameraValue(int req_id) const;
    float GetCameraFloat(int req_id) const;
    GLFWwindow *Window() const { return window; }
    /* Frame buffer size in pixels: what a window pixel coordinate (used by the
     * orthographic pipeline) is measured in. */
    int   Width() const { return static_cast<int>(swapChainExtent.width); }
    int   Height() const { return static_cast<int>(swapChainExtent.height); }
    bool  WindowCloseRequested() const {
        return window != nullptr && glfwWindowShouldClose(window) != 0;
    }
    /* Cursor position in frame buffer pixels, so that it can be compared with
     * the coordinates of a 2D sprite. */
    float GetPointerX() const;
    float GetPointerY() const;
    int   GetKeyTrigger(int key);        // number of presses since the last call
    int   GetKeyPress(int key);          // 1 while the key/button is held
    const EngineOptions &Options() const { return options; }
    int   RequestScreenshot(const std::string &path);  // grab at the next frame
    /* Asks the frame loop to stop; game scripts reach it by writing 1 into
     * PG_DISPLAY_CLOSE.  ShouldQuit() only reports it between two frames, so a
     * script never tears the engine down while it is being drawn. */
    void  RequestQuit() { quitRequested = true; }
    bool  QuitRequested() const { return quitRequested; }
    int   SetWindowTitle(const char *title);
    /* Told to the log when a script uses an attribute id this build does not
     * implement, so that a typo in a script is visible instead of silent. */
    void  ReportUnknownId(const char *what, int id) const;

    /* ---- services used by the Movie class ------------------------------ */
    Movie *GetMovie() { return movie.get(); }
    /* Replace the texture of `sprite` with a decoded video frame and reset its
     * source rectangle to the whole frame.  The old texture is destroyed once
     * no in-flight frame samples it any more. */
    int   ReplaceSpriteTexture(SpriteBase *sprite, const Bitmap &frame);
    /* Slot of the currently recorded frame, so that the caller can attach
     * resources to the right synchronisation domain. */
    uint32_t CurrentFrameSlot() const { return frameIndex; }
    /* Move `texture` into the release queue of the current frame slot. */
    void  RetireTexture(GPUTexture &texture);
    /* Engine services for textures (used by sprites and by the movie). */
    int   CreateTexture(const Bitmap &bitmap, GPUTexture &out);
    vk::raii::Device &Device() { return device; }

private:
    /* ---- vulkan helpers ------------------------------------------------ */
    static VKAPI_ATTR vk::Bool32 VKAPI_CALL debugCallback(
            vk::DebugUtilsMessageSeverityFlagBitsEXT severity,
            vk::DebugUtilsMessageTypeFlagsEXT type,
            const vk::DebugUtilsMessengerCallbackDataEXT *callbackData, void *userData);
    static VKAPI_ATTR void VKAPI_CALL framebufferSizeCallback(GLFWwindow *window, int width, int height);
    static VKAPI_ATTR void VKAPI_CALL keyCallback(GLFWwindow *window, int key, int scancode, int action, int mods);
    static VKAPI_ATTR void VKAPI_CALL mouseButtonCallback(GLFWwindow *window, int button, int action, int mods);
    static VKAPI_ATTR void VKAPI_CALL windowCloseCallback(GLFWwindow *window);
    static VKAPI_ATTR void VKAPI_CALL cursorPosCallback(GLFWwindow *window, double x, double y);

    void  createInstance();
    void  setupDebugMessenger();
    void  createSurface();
    bool  isDeviceSuitable(const vk::raii::PhysicalDevice &candidate);
    void  pickPhysicalDevice();
    /* What this device can hold in one texture, which is decided here and used
     * by every CreateTexture call after it. */
    void  readTextureLimit();
    /* The test knob behind forcedSuboptimalPresents, read once per run. */
    void  readPresentationKnob();
    void  createLogicalDevice();
    void  createSwapChain();
    void  createImageViews();
    void  createDepthResources();
    void  createRenderResources();   // shaders, layout, pipelines, sampler, buffers
    void  createDescriptorSetLayout();
    void  createPipelines();
    void  createVertexBuffer(size_t slot, size_t spriteCapacity);
    void  createIndexBuffer();
    void  createUniformBuffers();
    void  createDefaultTexture();
    void  createCommandPool();
    void  createCommandBuffers();
    void  createSyncObjects();
    /* Waits this slot's frame fence (the frame of two frames ago) and resets it.
     * Safe to call after a swapchain rebuild, which makes new fences that start out
     * signaled.  false means the fence would not wait: that is a fault, and the
     * caller leaves the frame loop. */
    bool  waitForFrameSlotFence();
    void  createReadbackBuffer();
    void  finishCapture();      // wait for the grabbed frame and write its PNG
    void  ensureDescriptorCapacity(size_t needed);

    void  cleanupSwapChain();
    /* Throws the swapchain and everything sized by it away and builds them again
     * at the size the window has now.  false means the caller must not draw:
     * either the window is gone (a minimised window has no surface at all, so this
     * waits for it to come back) or a step of the rebuild failed, which is a fault
     * and stops the run through ShouldQuit(). */
    bool  recreateSwapChain();
    /* Shuts every Vulkan object down, in dependency order.  Shutdown() calls it
     * before glfwTerminate(): the window surface has to be destroyed while GLFW
     * still owns the display it was created on, and a singleton's members are
     * only released at process exit, which is later than that. */
    void  releaseVulkanObjects();

    vk::Format findDepthFormat();
    uint32_t findMemoryType(uint32_t typeFilter, vk::MemoryPropertyFlags properties);
    void  createBuffer(vk::DeviceSize size, vk::BufferUsageFlags usage,
                       vk::MemoryPropertyFlags properties,
                       vk::raii::Buffer &buffer, vk::raii::DeviceMemory &memory);
    vk::raii::ImageView createImageView(vk::Image image, vk::Format format, vk::ImageAspectFlags aspects);
    vk::raii::ShaderModule createShaderModule(const std::vector<char> &code);
    /* A command buffer for a single use (a texture upload), already begun; the
     * caller records into it and submits it itself, with the fence that says when
     * its staging buffer may be used again. */
    vk::raii::CommandBuffer beginTemporaryCommands();
    /* One submit that carries a bitmap's texels into an image that has just been
     * created in UNDEFINED layout and leaves it in SHADER_READ_ONLY_OPTIMAL.
     * false with the reason logged: the texture is then valid but blank. */
    bool  uploadBitmapToImage(const void *pixels, vk::DeviceSize size, vk::Image image,
                              uint32_t width, uint32_t height);
    /* Frees one upload slot's staging buffer, dropping the mapping first (memory
     * that is still mapped is not how a buffer's storage is handed back) and in
     * the order Vulkan requires: buffer, then the memory bound to it. */
    void  releaseUploadStaging(uint32_t slot);
    /* Waits the uploads that are still on the queue and takes their fences back.
     * An upload is submitted between frames, after the frame whose fence the
     * release queue is waiting for, so no frame fence covers it: this is what says
     * a texel copy is finished before the image it filled is destroyed. */
    void  waitForUploads();
    void  recordCommandBuffer(uint32_t swapChainImageIndex, bool capture);

    /* CPU side frame preparation */
    void  markAllSpritesDirty();        // window resize / camera move invalidates vertices
    void  rebuildDrawList();            // sorted: 3D family back to front, then 2D by z
    void  uploadVertices();             // copies every dirty sprite's quad into this slot's buffer
    void  rebuildDescriptors();         // one descriptor set per draw group this frame
    void  updateUniformBuffers();       // the two projection matrices + global brightness
    void  drainRetiredResources();

    /* helpers shared with PGSS.cpp */
    static int  keyIdToGLFW(int engineKey);
    static int  glfwToKeyId(int glfwKey);
    void  registerKeyEvent(int engineKey, bool pressed);
};

} // namespace PGSS
#endif /* VKGRAPHICS_HPP_ */
