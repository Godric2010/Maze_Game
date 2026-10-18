#include "OpenGLRenderer.hpp"

#include <ranges>
#include <vector>
#include <algorithm>

#include "Lights/GPULightAssets.hpp"

namespace yarep::renderer::render_framework::open_gl {
    static auto MakeDrawAssetSortKey(const DrawAsset &mda) {
        return std::tuple{
            static_cast<uint8_t>(mda.render_state),
            mda.render_queue_index,
            mda.material.value,
            mda.mesh.value,
            mda.entity,
        };
    }

    OpenGlRenderer::OpenGlRenderer(const environment::WindowContext &window_context,
                                   asset_handling::AssetHandler *asset_handler,
                                   const std::shared_ptr<OpenGlMaterialLibrary> &material_library,
                                   const std::shared_ptr<OpenGlShaderLibrary> &shader_library,
                                   const std::shared_ptr<OpenGlMeshLibrary> &mesh_library,
                                   const std::shared_ptr<OpenGlTextureLibrary> &texture_library) {
        glewExperimental = GL_TRUE;
        const GLenum rc = glewInit();
        if (rc != GLEW_OK) {
            throw std::runtime_error("Failed to initialize GLEW");
        }
        m_window_size = math::Vec2{static_cast<float>(window_context.width), static_cast<float>(window_context.height)};
        glViewport(0, 0, window_context.drawable_width, window_context.drawable_height);
        m_bind_cache = std::make_unique<OpenGlBinder>();
        m_material_library = material_library;
        m_shader_manager = shader_library;
        m_mesh_manager = mesh_library;
        m_texture_manager = texture_library;
        m_asset_handler = asset_handler;
        m_camera_ubo = 0;
    }

    OpenGlRenderer::~OpenGlRenderer() = default;

    void OpenGlRenderer::Initialize() {
        const auto shader_handles = m_asset_handler->GetAllAssetHandlesOfType<asset_handling::ShaderAsset>();
        std::vector<std::tuple<assets::ShaderHandle, std::shared_ptr<const asset_handling::ShaderAsset> > > shaders;
        shaders.reserve(shader_handles.size());
        for (int i = 0; i < shader_handles.size(); ++i) {
            const auto shader_handle = shader_handles[i];
            const auto asset = m_asset_handler->GetAsset<asset_handling::ShaderAsset>(shader_handle);
            const auto tuple = std::make_tuple(shader_handle, asset);
            shaders.push_back(tuple);
        }

        m_shader_manager->CompileShaders(shaders);
        glGenBuffers(1, &m_camera_ubo);
        glBindBuffer(GL_UNIFORM_BUFFER, m_camera_ubo);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(CameraAsset), nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
        glBindBufferBase(GL_UNIFORM_BUFFER, camera_binding_point, m_camera_ubo);

        glGenBuffers(1, &m_lighting_ubo);
        glBindBuffer(GL_UNIFORM_BUFFER, m_lighting_ubo);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(GpuLightingData), nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
        glBindBufferBase(GL_UNIFORM_BUFFER, light_binding_point, m_lighting_ubo);

        const auto shader_handle = m_asset_handler->GetHandleFromName<asset_handling::ShaderAsset>("mesh_opaque");
        const auto shader_program = m_shader_manager->GetShaderProgram(shader_handle);
        if (!shader_program.has_value()) {
            throw std::runtime_error("Shader program not found");
        }
        const GLuint cam_block_index = glGetUniformBlockIndex(shader_program.value(), "Camera");
        if (cam_block_index != GL_INVALID_INDEX) {
            glUniformBlockBinding(shader_program.value(), cam_block_index, camera_binding_point);
        }

        const GLuint light_block_index = glGetUniformBlockIndex(shader_program.value(), "LightBlock");
        if (light_block_index != GL_INVALID_INDEX) {
            glUniformBlockBinding(shader_program.value(), light_block_index, light_binding_point);
        }

        glEnable(GL_MULTISAMPLE);
        int samples = 0;
        glGetIntegerv(GL_SAMPLES, &samples);
        spdlog::info("MSAA samples: {}", samples);
    }

    void OpenGlRenderer::PrepareFrame(const FrameData &frame_data) {
        BindCamera(frame_data.camera);
    }

    void OpenGlRenderer::DrawFrame(std::vector<DrawAsset> &draw_assets, const FrameData &frame_data) {
        m_draw_calls = 0;
        SortDrawAssets(draw_assets);
        for (auto draw_asset: draw_assets) {
            BindRenderPass(draw_asset.render_state);
            BindMaterial(draw_asset.material);

            if (draw_asset.render_state == asset_handling::RenderState::Opaque) {
                BindLights(frame_data.lights, draw_asset.light_indices, frame_data.ambient_light);
            }
            m_bind_cache->BindColor(m_context.shader_fields, draw_asset.color);
            BindMesh(draw_asset.mesh);
            DrawElement(draw_asset.model);
        }
        glBindVertexArray(0);
        glUseProgram(0);
    }

    void OpenGlRenderer::Shutdown() {
        m_mesh_manager->ClearMeshes();
        m_texture_manager->ClearTextures();
        m_shader_manager->ClearShaders();
        m_shader_manager.reset();
        m_material_library->ClearMaterials();
    }

    void OpenGlRenderer::BindCamera(const CameraAsset &camera) const {
        glBindBuffer(GL_UNIFORM_BUFFER, m_camera_ubo);
        glBufferSubData(GL_UNIFORM_BUFFER, 0, static_cast<GLsizeiptr>(sizeof(CameraAsset)), &camera);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
        glClearColor(0.1f, 0.1f, 0.2f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }

    void OpenGlRenderer::BindLights(const std::vector<LightAsset> &lights, const std::vector<uint32_t> &light_indices,
                                    const AmbientLightAsset &ambient) const {
        auto lighting_data = GpuLightingData{};
        lighting_data.ambient_color_intensity = math::Vec4(ambient.color.x,
                                                           ambient.color.y,
                                                           ambient.color.z,
                                                           ambient.intensity
        );
        uint32_t count = 0;
        for (const auto index: light_indices) {
            if (count >= max_point_lights) {
                break;
            }

            const auto &light = lights.at(index);
            const auto light_position = math::Vec4(light.position.x,
                                                   light.position.y,
                                                   light.position.z,
                                                   1.0f
            );
            const auto light_color_intensity = math::Vec4(light.color.x,
                                                          light.color.y,
                                                          light.color.z,
                                                          light.intensity
            );

            const auto light_attenuation = math::Vec4(light.constant_attenuation,
                                                      light.linear_attenuation,
                                                      light.quadratic_attenuation,
                                                      0.0f
            );

            lighting_data.point_light[count++] = PointLightAsset{
                .position = light_position,
                .color_intensity = light_color_intensity,
                .attenuation = light_attenuation,
            };
        }
        lighting_data.light_meta.x = static_cast<int>(count);

        constexpr auto buffer_size = static_cast<GLsizeiptr>(sizeof(GpuLightingData));
        glBindBuffer(GL_UNIFORM_BUFFER, m_lighting_ubo);
        glBufferSubData(GL_UNIFORM_BUFFER, 0, buffer_size, &lighting_data);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
    }

    void OpenGlRenderer::SortDrawAssets(std::vector<DrawAsset> &mesh_draw_assets) {
        std::ranges::sort(mesh_draw_assets,
                          [](const DrawAsset &a, const DrawAsset &b) {
                              const auto key_a = MakeDrawAssetSortKey(a);
                              const auto key_b = MakeDrawAssetSortKey(b);
                              return key_a < key_b;
                          }
        );
    }

    void OpenGlRenderer::BindRenderPass(const asset_handling::RenderState &render_state) {
        if (m_context.render_pass != render_state) {
            glBindVertexArray(0);
            glUseProgram(0);
            m_context.material = {};
            m_context.shader_fields = {};
            m_context.mesh = {};
            switch (render_state) {
                case asset_handling::RenderState::Opaque:
                    m_bind_cache->BindOpaquePassParameters();
                    m_context.projection_matrix = math::Mat4::identity();
                    break;
                case asset_handling::RenderState::UI:
                    m_bind_cache->BindUiPassParameters();
                    m_context.projection_matrix = math::orthographic(0.f,
                                                                     m_window_size.x,
                                                                     m_window_size.y,
                                                                     0.f,
                                                                     -1.0f,
                                                                     1.0f
                    );
                    break;
                default:
                    throw std::runtime_error("Unknown render state");
            }
            m_context.render_pass = render_state;
        }
    }

    void OpenGlRenderer::BindMaterial(const assets::MaterialHandle &material_handle) {
        if (m_context.material == material_handle || !material_handle) {
            return;
        }
        m_context.material = material_handle;
        const auto &material = m_material_library->Get(material_handle);
        BindShaders(material.shader);
        GLuint texture = 0;
        if (material.albedo_texture.texture) {
            const auto &texture_ref = m_texture_manager->GetTexture(material.albedo_texture.texture);
            texture = texture_ref.texture_id;
        }
        m_bind_cache->BindAlbedoTexture(m_context.shader_fields, texture);
        m_bind_cache->BindSpecularStrength(m_context.shader_fields, 0.5f);
        m_bind_cache->BindShininess(m_context.shader_fields, 32.0f);
    }

    void OpenGlRenderer::BindMesh(const assets::MeshHandle &mesh_handle) {
        if (m_context.mesh == mesh_handle) {
            return;
        }

        const auto &mesh = m_mesh_manager->GetMesh(mesh_handle);
        m_context.mesh = mesh_handle;
        m_context.mesh_indices_count = m_bind_cache->BindMesh(mesh);
    }

    void OpenGlRenderer::BindShaders(const assets::ShaderHandle &shader) {
        const auto shader_program = m_shader_manager->GetShaderProgram(shader);
        if (!shader_program.has_value()) {
            throw std::runtime_error("Shader program not found");
        }
        m_context.shader_fields = m_bind_cache->BindShaderFields(shader_program.value());
        m_bind_cache->BindShader();
    }

    void OpenGlRenderer::DrawElement(const math::Mat4 &model_matrix) {
        if (m_context.mesh_indices_count == 0) {
            return;
        }
        const math::Mat4 model_projection_matrix = m_context.projection_matrix * model_matrix;
        const math::Mat3 normal_matrix = math::normal_matrix(model_matrix);
        m_bind_cache->BindModelMatrix(m_context.shader_fields, model_projection_matrix);
        m_bind_cache->BindNormalMatrix(m_context.shader_fields, normal_matrix);
        glDrawElements(GL_TRIANGLES, m_context.mesh_indices_count, GL_UNSIGNED_INT, nullptr);
        m_draw_calls++;
    }
}
