// SPDX-License-Identifier: BSD-3-Clause
// Included in era_d3d11x.cpp: capture/replay uses the existing ERA objects and submission path.
namespace {
using CaptureBytes=std::vector<std::uint8_t>;
enum class CaptureObject : UINT {buffer,texture,shader,layout,raster,depth,blend,sampler,view};
struct CaptureRegion {
    UINT64 address,size,attributes;UINT flags,reserved=0; // graphics, XMem, host shadow
};
struct CaptureMapping {UINT64 region,offset,bytes;UINT esram,reserved=0;};
struct CapturePatch {UINT64 region,offset;CaptureBytes bytes;};
struct CaptureImage {UINT object;UINT64 bytes;std::string hash;};
struct CaptureFrameInfo {UINT64 first=0,last=0;UINT source=0,width=0,height=0,format=0,display=0,reserved=0;};
struct CaptureRead {UINT64 region,offset,bytes;};
struct CaptureConfig {std::wstring path;UINT frame_draws=4000,commands=16;bool armed=false,frame=false;UINT observations=0;std::string title_hash,abi_hash,runtime_hash;};
std::mutex capture_configuration_mutex;
std::unique_ptr<CaptureConfig> capture_configuration;
thread_local bool inside_graphics_capture=false;
struct CaptureScope {bool prior=inside_graphics_capture;CaptureScope(){inside_graphics_capture=true;}~CaptureScope(){inside_graphics_capture=prior;}};
void capture_require(HRESULT result,const char* what) {if(FAILED(result))throw capture::Error(std::string(what)+" HRESULT="+std::to_string(UINT(result)));}
template<class T> CaptureBytes capture_pod_bytes(const T& value) {capture::Writer out;out.pod(value);return std::move(out.bytes);}
bool capture_draw_operation(UINT kind) {return kind==RecordedCommand::draw || kind==RecordedCommand::draw_indexed || kind==RecordedCommand::dispatch;}
bool capture_supported_operation(UINT kind) {
    return capture_draw_operation(kind) || kind==RecordedCommand::clear_color || kind==RecordedCommand::clear_depth ||
        kind==RecordedCommand::clear_uav || kind==RecordedCommand::generate_mips || kind==RecordedCommand::min_lod ||
        kind==RecordedCommand::update || kind==RecordedCommand::copy_resource || kind==RecordedCommand::resolve || kind==RecordedCommand::write_value || kind==RecordedCommand::gpu_event || kind==RecordedCommand::copy_structure_count ||
        kind==RecordedCommand::gpu_wait || kind==RecordedCommand::cache_flush;
}

struct CaptureLabelMemory {
    TitleGpuResource gpu;
    Microsoft::WRL::ComPtr<ID3D12Fence> lifetime_fence;
    ~CaptureLabelMemory(){if(gpu.representation && FAILED(release_title_gpu_resource(gpu,lifetime_fence.Get(),0,true)))__fastfail(FAST_FAIL_FATAL_APP_EXIT);}
    static std::shared_ptr<CaptureLabelMemory> retain(Device* device,void* address) {
        auto owner=std::make_shared<CaptureLabelMemory>();
        capture_require(device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&owner->lifetime_fence)),"label ownership fence");
        const auto hr=acquire_title_gpu_buffer(address,sizeof(UINT),device->d3d12,owner->gpu,D3D12_RESOURCE_FLAG_NONE,true,true);
        if(FAILED(hr))std::fprintf(stderr,"xone-era: capture label ownership refused address=%p hr=0x%08lX\n",address,hr);
        capture_require(hr,"label requires registered canonical ownership");
        return owner;
    }
};

struct CaptureBuilder {
    Device* device;
    bool whole_frame=false;
    std::unordered_map<GraphicsObject*,UINT> ids;
    std::vector<CaptureBytes> objects;
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> retained;
    std::map<UINT64,CaptureRegion> regions;
    std::map<std::pair<UINT64,UINT64>,CaptureMapping> mappings;
    struct Used {GraphicsObject* object;bool write;UINT first;TitleGpuCaptureWatch watch;UINT64 writes=0,reads=0;std::vector<CaptureRead> ranges;TitleGpuClearState clear;
        bool nonconstant=false,constant_valid=false,constant_eligible=false,constant_missing=false;
        bool buffer_eligible=false,buffer_missing=false,unverified_read=false;UINT64 constant_reads=0,buffer_reads=0;CaptureBytes constant_input;};
    std::vector<Used> used;
    std::unordered_set<Buffer*> constant_bindings;
    std::unordered_set<Buffer*> buffer_bindings;
    struct Label {std::shared_ptr<CaptureLabelMemory> memory;TitleGpuCaptureWatch watch;UINT64 writes=0,reads=0;UINT value=0;bool initial=true;};
    std::map<UINT64,Label> labels;
    std::vector<CapturePatch> initial,expected;
    std::vector<CaptureImage> images;
    SIZE_T captured_bytes=0,metadata_bytes=0;
    explicit CaptureBuilder(Device* value,bool whole=false):device(value),whole_frame(whole) {}
    void account(SIZE_T bytes) {
        if(bytes>capture::byte_limit-captured_bytes-metadata_bytes)throw capture::Error("capture metadata exceeds budget");metadata_bytes+=bytes;
    }
    static TitleGpuResource& gpu(GraphicsObject* object) {
        if(object->vtable==buffer_vtable().data())return static_cast<Buffer*>(object)->gpu;
        if(object->vtable==texture_vtable().data())return static_cast<Texture*>(object)->gpu;
        throw capture::Error("capture object is not a resource");
    }
    void remember_mapping(const TitleGpuCaptureSpan& span) {
        const CaptureRegion region{span.region,span.region_bytes,span.attributes,UINT(span.graphics)|(UINT(span.xmem)<<1)|(UINT(span.host_shadow)<<2)};
        const auto [found,inserted]=regions.emplace(span.region,region);
        if(!inserted && (found->second.size!=region.size || found->second.attributes!=region.attributes || found->second.flags!=region.flags))throw capture::Error("capture region changed");
        const CaptureMapping mapping{span.region,span.mapping_offset,span.mapping_bytes,span.esram_page};
        const auto [at,added]=mappings.emplace(std::pair{span.region,span.mapping_offset},mapping);
        if(!added && (at->second.bytes!=mapping.bytes || at->second.esram!=mapping.esram))throw capture::Error("capture mapping changed");
    }
    void memory(GraphicsObject* object,UINT first,std::vector<CapturePatch>& destination) {
        std::vector<TitleGpuCaptureSpan> spans;capture_require(snapshot_title_gpu_capture(gpu(object),first,spans,capture::byte_limit-captured_bytes-metadata_bytes),"capture memory/budget");
        for(auto& span:spans) {
            remember_mapping(span);
            account(sizeof(CaptureRegion)+sizeof(CaptureMapping)+24);
            if(span.bytes.size()>capture::byte_limit-captured_bytes-metadata_bytes)throw capture::Error("capture exceeds 1 GiB");
            captured_bytes+=span.bytes.size();destination.push_back({span.region,span.offset,std::move(span.bytes)});
        }
    }
    void use(GraphicsObject* object,bool write=false,UINT first=0) {
        if(!object)return;
        for(auto& entry:used)if(entry.object==object){entry.write|=write;entry.first=(std::min)(entry.first,first);return;}
        used.push_back({object,write,first});
    }
    static bool small_dynamic_constant(GraphicsObject* object) {
        if(!object || object->vtable!=buffer_vtable().data())return false;
        const auto* buffer=static_cast<Buffer*>(object);const auto& d=buffer->desc.standard;
        return d.Usage==D3D11_USAGE_DYNAMIC && d.BindFlags==D3D11_BIND_CONSTANT_BUFFER && d.CPUAccessFlags==D3D11_CPU_ACCESS_WRITE &&
            !d.MiscFlags && d.ByteWidth && d.ByteWidth<4096 && buffer->gpu.size==d.ByteWidth;
    }
    static bool small_read_buffer(GraphicsObject* object) {
        if(!object || object->vtable!=buffer_vtable().data())return false;
        const auto* buffer=static_cast<Buffer*>(object);const auto& d=buffer->desc.standard;
        constexpr UINT binds=D3D11_BIND_VERTEX_BUFFER|D3D11_BIND_INDEX_BUFFER|D3D11_BIND_SHADER_RESOURCE;
        constexpr UINT misc=D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS|D3D11_RESOURCE_MISC_BUFFER_STRUCTURED|D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
        return d.Usage!=D3D11_USAGE_STAGING && !(d.BindFlags&~binds) && !(d.MiscFlags&~misc) &&
            !(d.CPUAccessFlags&~D3D11_CPU_ACCESS_WRITE) && d.ByteWidth && d.ByteWidth<4096 && buffer->gpu.size==d.ByteWidth;
    }
    void buffer_binding(GraphicsObject* object) {if(object && object->vtable==buffer_vtable().data())buffer_bindings.insert(static_cast<Buffer*>(object));}
    void nonconstant_read(GraphicsObject* object) {for(auto& entry:used)if(entry.object==object){entry.nonconstant=true;return;}}
    UINT object(GraphicsObject* value) {
        if(!value)return 0;
        if(const auto found=ids.find(value);found!=ids.end())return found->second;
        if(objects.size()>=capture::record_limit)throw capture::Error("too many capture objects");
        capture::Writer out;
        if(value->vtable==buffer_vtable().data()) {
            auto* buffer=static_cast<Buffer*>(value);out.pod(CaptureObject::buffer);out.pod(buffer->desc);
            out.pod(UINT64(reinterpret_cast<std::uintptr_t>(buffer->allocation_start)));out.pod(UINT(buffer->borrowed));out.pod(UINT(buffer->gpu.deferred_native));use(value);
        } else if(value->vtable==texture_vtable().data()) {
            auto* texture=static_cast<Texture*>(value);
            out.pod(CaptureObject::texture);out.pod(UINT(texture->layout.resource_desc.Dimension));out.pod(UINT64(texture->layout.bytes));
            if(texture->volume)out.pod(texture->volume_desc);else if(texture->texture1d)out.pod(texture->texture1d_desc);else out.pod(texture->desc);
            out.pod(texture->layout.tile_mode);
            out.pod(UINT(texture->layout.streaming));out.pod(UINT64(reinterpret_cast<std::uintptr_t>(texture->canonical)));
            out.pod(texture->gpu.clear.depth);out.pod(UINT(texture->gpu.clear.stencil));out.pod(UINT(texture->gpu.clear.known));
            UINT first=0;if(texture->layout.streaming)capture_require(title_gpu_texture_first_resident_mip(texture->gpu,first),"capture resident mip");
            use(value,false,first);
        } else if(value->vtable==shader_vtable().data()) {
            auto* shader=static_cast<Shader*>(value);out.pod(CaptureObject::shader);out.pod(shader->stage);out.blob(shader->code);
        } else if(value->vtable==input_layout_vtable().data()) {
            auto* layout=static_cast<InputLayout*>(value);out.pod(CaptureObject::layout);out.pod(UINT(layout->elements.size()));
            for(auto element:layout->elements){out.string(element.SemanticName);element.SemanticName=nullptr;out.pod(element);}
            if(layout->capture_creation_code.empty())throw capture::Error("input layout predates opt-in capture");
            out.blob(layout->capture_creation_code);out.blob(layout->signature);
        } else if(value->vtable==raster_state_vtable().data()) {out.pod(CaptureObject::raster);out.pod(static_cast<RasterState*>(value)->desc);
        } else if(value->vtable==depth_state_vtable().data()) {out.pod(CaptureObject::depth);out.pod(static_cast<DepthState*>(value)->desc);
        } else if(value->vtable==blend_state_vtable().data()) {out.pod(CaptureObject::blend);out.pod(static_cast<BlendState*>(value)->desc);
        } else if(value->vtable==sampler_vtable().data()) {auto* sampler=static_cast<Sampler*>(value);out.pod(CaptureObject::sampler);out.pod(sampler->desc);out.pod(sampler->extended_descriptor);
        } else if(value->vtable[1]==reinterpret_cast<const void*>(&view_add_ref) && value->vtable[2]==reinterpret_cast<const void*>(&view_release)) {
            auto* view=static_cast<BufferView*>(value);
            // create_srv recreates the runtime's immutable identity FMASK from the MSAA source descriptor.
            if(view->counter_buffer && !whole_frame)throw capture::Error("counter bindings require whole-frame capture");
            out.pod(CaptureObject::view);out.pod(view->view_type);out.pod(object(view->resource));
            switch(view->view_type) {
            case 0:out.pod(view->rtv_desc);break;case 1:out.pod(view->dsv_desc);break;case 2:out.pod(view->srv_desc);break;case 3:out.pod(view->desc);break;
            default:throw capture::Error("unsupported captured view");
            }
            if(view->view_type==2)out.pod(view->native_srv);
            else use(view->resource,true);
            if(whole_frame) {
                const auto counter=object(view->counter_buffer);out.pod(counter);
                if(view->counter_buffer)use(view->counter_buffer,true);
            }
        } else throw capture::Error("unsupported capture object");
        // Dependencies were inserted first, so every file reference points backwards.
        account(out.bytes.size()+8);retained.emplace_back(reinterpret_cast<IUnknown*>(value));const auto id=UINT(objects.size()+1);ids.emplace(value,id);objects.push_back(std::move(out.bytes));return id;
    }
    template<class T,std::size_t N> void slots(capture::Writer& out,const std::array<T*,N>& values) {for(auto* value:values)out.pod(object(value));}
    CaptureBytes state(Context& state) {
        capture::Writer out;UINT64 topology=0;std::memcpy(&topology,state.inline_state.data()+0x170-32,sizeof topology);
        out.pod(topology);out.pod(state.creation_flags);out.pod(state.viewports);out.pod(state.viewport_count);out.pod(state.scissors);out.pod(state.scissor_count);
        out.pod(state.stencil_reference);out.pod(state.sample_mask);out.pod(state.blend_factor);
        slots(out,state.render_targets);out.pod(object(state.depth_target));out.pod(object(state.raster_state));out.pod(object(state.depth_state));out.pod(object(state.blend_state));
        slots(out,state.shaders);out.pod(object(state.compute_shader));out.pod(object(state.input_layout));
        slots(out,state.compute_samplers);slots(out,state.pixel_samplers);slots(out,state.vertex_samplers);slots(out,state.geometry_samplers);
        slots(out,state.compute_uavs);slots(out,state.pixel_uavs);
        for(const auto& stage:state.shader_resources)slots(out,stage);
        for(const auto& stage:state.constants)slots(out,stage);
        out.pod(state.constant_ranges);slots(out,state.vertex_buffers);out.pod(state.vertex_strides);out.pod(state.vertex_offsets);
        out.pod(object(state.index_buffer));out.pod(state.index_format);out.pod(state.index_offset);
        return std::move(out.bytes);
    }
    void patches(capture::Writer& out,const std::vector<CapturePatch>& patches) {
        out.pod(UINT(patches.size()));for(const auto& patch:patches){out.pod(patch.region);out.pod(patch.offset);out.blob(patch.bytes);}
    }
    std::vector<CaptureBytes> encode(CommandList* list,const Context& inherited,const CurrentVersions& versions) {
        constant_bindings.clear();
        buffer_bindings.clear();
        std::vector<CaptureBytes> commands;
        const auto version=[&](Buffer*& slot) {const auto found=versions.find(slot);if(found==versions.end())return;auto* next=reinterpret_cast<Buffer*>(found->second.Get());
            if(next==slot)return;if(next)add_ref(next);if(slot)buffer_release(slot);slot=next;};
        std::vector<std::unique_ptr<Context>> owners;
        for(const auto& original:list->commands) {
            if(!capture_supported_operation(original->kind))throw capture::Error("unrepresented command-list operation");
            capture::Writer command;command.pod(UINT(original->kind));
            if(!capture_draw_operation(original->kind)) {
                if(original->kind==RecordedCommand::copy_structure_count) {
                    auto* target=reinterpret_cast<GraphicsObject*>(original->update_resource.Get());
                    if(!original->view || !original->view->counter_buffer)throw capture::Error("captured structure count has no counter");
                    if(!target || target->vtable!=buffer_vtable().data() || original->update_offset>static_cast<Buffer*>(target)->desc.standard.ByteWidth ||
                        static_cast<Buffer*>(target)->desc.standard.ByteWidth-original->update_offset<4)throw capture::Error("unsupported captured structure count range");
                    command.pod(this->object(target));command.pod(original->update_offset);command.pod(this->object(original->view));use(target,true);
                } else if(original->kind==RecordedCommand::gpu_event) {
                    if(original->count!=0x407 && original->count!=0x80000001u)throw capture::Error("unsupported captured GPU event");
                    command.pod(original->count);
                } else if(original->kind==RecordedCommand::gpu_wait || original->kind==RecordedCommand::cache_flush) {
                    // Each captured operation is already its own ordered submission; replay keeps the same idle retirement/barrier call.
                    if(!graphics_frame_capture_requested.load())throw capture::Error("GPU waits and cache flushes require whole-frame capture");
                    if(original->kind==RecordedCommand::cache_flush) {
                        if(original->count && original->count!=0x400000 && original->count!=0x80c00000u)throw capture::Error("unsupported captured cache flush");
                        command.pod(original->count);
                    }
                } else if(original->kind==RecordedCommand::write_value) {
                    if(!graphics_frame_capture_requested.load())throw capture::Error("labels require whole-frame capture");
                    const auto address=UINT64(reinterpret_cast<std::uintptr_t>(original->destination));
                    auto found=labels.find(address);
                    if(found==labels.end()) {
                        Label label;label.memory=CaptureLabelMemory::retain(device,original->destination);
                        const auto observed=observe_title_gpu_capture(label.memory->gpu,0,label.memory,label.watch);
                        if(observed!=S_OK) {
                            // CPU-only XMem backing has no remappable commits. Its canonical lifetime pin is sufficient;
                            // snapshot its exact four bytes at each packet rather than invent a graphics page watch.
                            std::vector<TitleGpuCaptureSpan> spans;capture_require(snapshot_title_gpu_capture(label.memory->gpu,0,spans,4),"CPU label ownership");
                            if(observed!=S_FALSE || spans.size()!=1 || !spans[0].xmem || spans[0].graphics || spans[0].esram_page!=UINT_MAX)
                                throw capture::Error("label observation unavailable");
                        }
                        found=labels.emplace(address,std::move(label)).first;
                    }
                    original->destination_owner=found->second.memory;command.pod(address);command.pod(original->count);
                } else if(original->kind==RecordedCommand::update) {
                    auto* target=reinterpret_cast<GraphicsObject*>(original->update_resource.Get());
                    command.pod(this->object(target));command.pod(original->update_subresource);command.pod(original->update_offset);
                    command.pod(original->update_row_pitch);command.pod(original->update_slice_pitch);command.blob(original->update_bytes);this->use(target,true);
                } else if(original->kind==RecordedCommand::copy_resource || original->kind==RecordedCommand::resolve) {
                    auto* destination=reinterpret_cast<GraphicsObject*>(original->update_resource.Get());
                    auto* source=reinterpret_cast<GraphicsObject*>(original->copy_source.Get());
                    command.pod(this->object(destination));command.pod(this->object(source));nonconstant_read(source);
                    for(auto& entry:used)if(entry.object==source)entry.unverified_read=true;
                    const auto& r=original->copy_region;
                    command.pod(std::array<UINT,5>{r.destination_subresource,r.x,r.y,r.z,r.source_subresource});command.pod(r.box);
                    command.pod(UINT(r.has_box));command.pod(UINT(original->partial_copy));command.pod(original->count);this->use(destination,true);
                } else {
                    if(original->kind==RecordedCommand::generate_mips && original->view)this->use(original->view->resource,true);
                    if(original->kind==RecordedCommand::min_lod) {
                        UINT first=0;if(!original->view || !srv_mip_clamp(original->view->native_srv,first))throw capture::Error("unsupported captured LOD view");
                    }
                    command.pod(this->object(original->view));command.pod(original->color);command.pod(original->depth);
                    command.pod(original->clear_flags);command.pod(original->stencil);command.pod(original->clear_values);command.pod(UINT(original->uav_float));
                }
                this->account(command.bytes.size()+8);commands.push_back(std::move(command.bytes));continue;
            }
            auto state=capture_draw_state(original->state.get());resolve_command_bindings(*state,inherited);
            for(auto& stage:state->constants)for(auto& slot:stage)version(slot);for(auto& slot:state->vertex_buffers)version(slot);version(state->index_buffer);
            if(original->kind==RecordedCommand::dispatch)capture_require(refresh_compute_shader(state.get()),"capture compute state");
            else capture_require(refresh_graphics_bindings(state.get()),"capture draw state");
            command.pod(original->count);command.pod(original->first);command.pod(original->base);
            auto* indirect=reinterpret_cast<GraphicsObject*>(original->indirect_buffer.Get());
            command.pod(original->instances);command.pod(original->first_instance);command.pod(this->object(indirect));command.pod(original->indirect_offset);
            command.blob(this->state(*state));nonconstant_read(indirect);
            buffer_binding(indirect);
            if(original->kind==RecordedCommand::dispatch) {
                UINT count=0;
                if(state->compute_shader)for(const auto& binding:state->compute_shader->bindings)if(binding.Type==D3D_SIT_CBUFFER) {
                    if(binding.BindPoint>state->constants[3].size() || binding.BindCount>state->constants[3].size()-binding.BindPoint)
                        throw capture::Error("capture compute constant binding range");
                    count=(std::max)(count,binding.BindPoint+binding.BindCount);
                }
                // Compute builds a contiguous CBV table, including gaps between declared registers.
                for(UINT slot=0;slot<count;++slot)if(auto* buffer=state->constants[3][slot])constant_bindings.insert(buffer);
                UINT srvs=0;if(state->compute_shader)for(const auto& binding:state->compute_shader->bindings)
                    if(binding.Type==D3D_SIT_TBUFFER || binding.Type==D3D_SIT_TEXTURE || binding.Type==D3D_SIT_STRUCTURED || binding.Type==D3D_SIT_BYTEADDRESS) {
                        if(binding.BindPoint>state->shader_resources[5].size() || binding.BindCount>state->shader_resources[5].size()-binding.BindPoint)
                            throw capture::Error("capture compute resource binding range");
                        srvs=(std::max)(srvs,binding.BindPoint+binding.BindCount);
                    }
                for(UINT slot=0;slot<srvs;++slot)if(auto* view=state->shader_resources[5][slot])buffer_binding(view->resource);
            } else for(UINT stage=0;stage<3;++stage)if(auto* shader=state->shaders[stage]) {
                if(!shader->bindings_valid)throw capture::Error("capture invalid graphics binding table");
                for(UINT slot:shader->precomputed_tables[0].slots) {
                    if(slot>=state->constants[stage].size())throw capture::Error("capture graphics constant binding range");
                    if(auto* buffer=state->constants[stage][slot])constant_bindings.insert(buffer);
                }
                for(UINT slot:shader->precomputed_tables[1].slots) {
                    const UINT resources=stage==2 ? 3:stage==1 ? 0:4;
                    if(slot>=state->shader_resources[resources].size())throw capture::Error("capture graphics resource binding range");
                    if(auto* view=state->shader_resources[resources][slot])buffer_binding(view->resource);
                }
            }
            if(original->kind!=RecordedCommand::dispatch) {
                for(UINT mask=vertex_input_slots(state.get())&state->vb_bound_mask;mask;mask&=mask-1)buffer_binding(state->vertex_buffers[std::countr_zero(mask)]);
                if(original->kind==RecordedCommand::draw_indexed)buffer_binding(state->index_buffer);
            }
            for(auto* vertex:state->vertex_buffers)nonconstant_read(vertex);nonconstant_read(state->index_buffer);
            for(const auto& stage:state->shader_resources)for(auto* view:stage)if(view)nonconstant_read(view->resource);
            this->account(command.bytes.size()+8);commands.push_back(std::move(command.bytes));owners.push_back(std::move(state));
        }
        return commands;
    }
    CaptureBytes file(UINT flags,const std::vector<CaptureBytes>& commands,const CaptureConfig& provenance,const CaptureFrameInfo* frame=nullptr,const std::string& output_hash={}) {
        capture::Writer out;out.string(frame ? "era_frame_stream":"era_command_stream");out.pod(UINT(frame ? 9:5));out.pod(flags);
        out.string(provenance.title_hash);out.string(provenance.abi_hash);out.string(xg_identity);out.string(provenance.runtime_hash);
        if(frame){out.pod(*frame);out.string(output_hash);}
        out.pod(UINT(regions.size()));for(const auto& [key,region]:regions)out.pod(region);
        out.pod(UINT(mappings.size()));for(const auto& [key,mapping]:mappings)out.pod(mapping);
        patches(out,initial);out.pod(UINT(objects.size()));for(const auto& object:objects)out.blob(object);
        out.pod(UINT(commands.size()));for(const auto& command:commands)out.blob(command);patches(out,expected);
        out.pod(UINT(images.size()));for(const auto& image:images){out.pod(image.object);out.pod(image.bytes);out.string(image.hash);}return std::move(out.bytes);
    }
};

std::string capture_native_frame_image(Device*,ID3D12Resource*);
struct CaptureFrame {
    CaptureBuilder builder;
    CaptureFrameInfo info;
    Microsoft::WRL::ComPtr<IUnknown> chain;
    std::vector<CaptureBytes> packets;
    std::vector<TitleGpuCaptureWatch> rearm;
    std::map<UINT64,std::vector<std::pair<UINT64,UINT64>>> covered;
    UINT commands=0;
    UINT64 constant_ingress_reads=0,constant_page_changes=0,constant_unused_bindings=0,buffer_ingress_reads=0;bool constant_mismatch=false;
    UINT packet_kind=UINT_MAX,operation_kind=UINT_MAX;SIZE_T operation_index=0;
    bool presented=false;
    ULONGLONG started=GetTickCount64();
    std::string output_hash;
    explicit CaptureFrame(DxgiObject* value,Texture* source,UINT64 first):builder(value->device,true),chain(reinterpret_cast<IUnknown*>(value)) {
        info.first=first;info.source=builder.object(source);info.width=source->desc.standard.Width;info.height=source->desc.standard.Height;
        info.format=UINT(strip_srgb(value->requested_desc.Format));info.display=value->display ? 1:0;
    }
    void limit() const {if(GetTickCount64()-started>120000 || packets.size()>=capture::record_limit)throw capture::Error("frame capture duration/packet limit");}
    void span(TitleGpuCaptureSpan& source,std::vector<CapturePatch>& destination,bool initial) {
        builder.remember_mapping(source);builder.account(88);
        const auto emit=[&](SIZE_T offset,SIZE_T bytes) {
            if(bytes>capture::byte_limit-builder.captured_bytes-builder.metadata_bytes)throw capture::Error("frame capture memory budget");
            CaptureBytes data(source.bytes.begin()+offset,source.bytes.begin()+offset+bytes);builder.captured_bytes+=bytes;
            destination.push_back({source.region,source.offset+offset,std::move(data)});
        };
        if(!initial){emit(0,source.bytes.size());return;}
        // A later alias may already contain a preceding GPU result: never load that future image at frame start.
        const UINT64 space=source.esram_page==UINT_MAX ? source.region:0;
        const UINT64 first=source.esram_page==UINT_MAX ? source.offset:UINT64(source.esram_page)*65536+source.offset-source.mapping_offset;
        const UINT64 last=first+source.bytes.size();auto& ranges=covered[space];UINT64 cursor=first;
        for(const auto& range:ranges) {
            if(range.second<=cursor)continue;if(range.first>=last)break;
            if(cursor<range.first)emit(SIZE_T(cursor-first),SIZE_T((std::min)(last,range.first)-cursor));
            cursor=(std::max)(cursor,range.second);if(cursor>=last)break;
        }
        if(cursor<last)emit(SIZE_T(cursor-first),SIZE_T(last-cursor));
        ranges.emplace_back(first,last);std::sort(ranges.begin(),ranges.end());
        for(SIZE_T i=1;i<ranges.size();) {
            if(ranges[i].first<=ranges[i-1].second){ranges[i-1].second=(std::max)(ranges[i-1].second,ranges[i].second);ranges.erase(ranges.begin()+i);}
            else ++i;
        }
    }
    void inputs(std::vector<CapturePatch>& patches,std::vector<CaptureRead>& reads) {
        for(auto& entry:builder.used) {
            entry.constant_reads=0;entry.constant_eligible=false;entry.constant_missing=false;
            entry.buffer_reads=0;entry.buffer_eligible=false;entry.buffer_missing=false;
            auto& gpu=builder.gpu(entry.object);bool initial=!entry.watch.state;
            if(entry.object->vtable==texture_vtable().data()) {
                auto* texture=static_cast<Texture*>(entry.object);UINT resident=0;
                if(texture->layout.streaming && (title_gpu_texture_first_resident_mip(gpu,resident)!=S_OK || resident!=entry.first))throw capture::Error("frame residency changed");
            }
            if(initial) {
                if(gpu.clear.bypass_htile)throw capture::Error("frame input uses unrepresented HTILE bypass state");
                auto owner=std::make_shared<Microsoft::WRL::ComPtr<IUnknown>>(reinterpret_cast<IUnknown*>(entry.object));
                const auto observed=observe_title_gpu_capture(gpu,entry.first,std::move(owner),entry.watch);
                if(observed!=S_OK) {
                    const bool texture=entry.object->vtable==texture_vtable().data();const auto desc=texture ? static_cast<Texture*>(entry.object)->layout.resource_desc:D3D12_RESOURCE_DESC{};
                    std::fprintf(stderr,"xone-era: frame input observation object=%u texture=%u width=%llu height=%u mips=%u format=%u streaming=%u write=%u\n",
                        builder.ids.at(entry.object),UINT(texture),desc.Width,desc.Height,UINT(desc.MipLevels),UINT(desc.Format),UINT(texture && static_cast<Texture*>(entry.object)->layout.streaming),UINT(entry.write));
                    throw capture::Error("frame input observation unavailable");
                }
                entry.clear=gpu.clear;
            } else if(gpu.clear.depth!=entry.clear.depth || gpu.clear.stencil!=entry.clear.stencil || gpu.clear.known!=entry.clear.known || gpu.clear.bypass_htile!=entry.clear.bypass_htile)
                throw capture::Error("frame clear registers changed without a recorded operation");
            UINT64 writes=0,publications=0;
            capture_require(title_gpu_capture_cpu_epochs(entry.watch,writes,publications),"frame observation invalidated");
            if(!initial && publications!=entry.reads)reads.insert(reads.end(),entry.ranges.begin(),entry.ranges.end());
            const bool checkpoint=(builder.small_dynamic_constant(entry.object) && !entry.nonconstant || builder.small_read_buffer(entry.object)) && !entry.write && !entry.unverified_read;
            const bool changed=initial || writes!=entry.writes;
            if(changed || (checkpoint && !entry.constant_valid)) {
                std::vector<TitleGpuCaptureSpan> spans;
                if(snapshot_title_gpu_capture_observed(entry.watch,spans,capture::byte_limit-builder.captured_bytes-builder.metadata_bytes,writes,&publications)!=S_OK)
                    throw capture::Error("frame input snapshot unavailable/budget");
                if(checkpoint) {
                    if(entry.constant_input.empty()){builder.account(gpu.size);entry.constant_input.resize(gpu.size);}
                    SIZE_T at=0;for(const auto& source:spans) {
                        if(source.bytes.size()>entry.constant_input.size()-at)throw capture::Error("constant checkpoint exceeds resource");
                        std::copy(source.bytes.begin(),source.bytes.end(),entry.constant_input.begin()+at);at+=source.bytes.size();
                    }
                    if(at!=entry.constant_input.size())throw capture::Error("incomplete constant checkpoint");entry.constant_valid=true;
                }
                for(auto& source:spans)if(changed) {
                    if(initial)entry.ranges.push_back({source.region,source.offset,UINT64(source.bytes.size())});
                    span(source,initial ? builder.initial:patches,initial);
                }
            }
            entry.writes=writes;entry.reads=publications;
        }
        // Only bounded read-only inputs can use ingress proofs; an overlapping writer keeps the strict guard.
        for(auto& entry:builder.used)if(entry.constant_valid && !entry.write && !entry.unverified_read &&
            (builder.small_dynamic_constant(entry.object) && !entry.nonconstant || builder.small_read_buffer(entry.object))) {
            entry.constant_eligible=builder.small_dynamic_constant(entry.object) && !entry.nonconstant;
            entry.buffer_eligible=builder.small_read_buffer(entry.object);
            for(const auto& other:builder.used)if(other.write) {
                bool shared=false;capture_require(title_gpu_capture_shared_pages(entry.watch,other.watch,shared),"constant input alias observation");
                if(shared) {
                    bool overlap=false;capture_require(title_gpu_resources_overlap(builder.gpu(entry.object),builder.gpu(other.object),overlap),"constant input writer overlap");
                    if(overlap){entry.constant_eligible=false;entry.buffer_eligible=false;break;}
                }
            }
            if(entry.constant_eligible && !builder.constant_bindings.contains(static_cast<Buffer*>(entry.object)))++constant_unused_bindings;
        }
        for(auto& [address,label]:builder.labels) {
            if(!label.watch.state) {
                std::vector<TitleGpuCaptureSpan> spans;capture_require(snapshot_title_gpu_capture(label.memory->gpu,0,spans,4),"CPU label snapshot");
                if(spans.size()!=1 || spans[0].bytes.size()!=4)throw capture::Error("CPU label range changed");
                UINT value=0;std::memcpy(&value,spans[0].bytes.data(),4);
                if(label.initial || value!=label.value)span(spans[0],label.initial ? builder.initial:patches,label.initial);
                label.initial=false;label.value=value;continue;
            }
            UINT64 writes=0,publications=0;capture_require(title_gpu_capture_cpu_epochs(label.watch,writes,publications),"label mapping invalidated");
            std::vector<TitleGpuCaptureSpan> spans;
            if(label.initial || writes!=label.writes || publications!=label.reads) {
                if(snapshot_title_gpu_capture_observed(label.watch,spans,4,writes,&publications)!=S_OK)throw capture::Error("label snapshot unavailable");
                for(auto& source:spans) {
                    if(!label.initial && publications!=label.reads)reads.push_back({source.region,source.offset,UINT64(source.bytes.size())});
                    if(label.initial || writes!=label.writes)span(source,label.initial ? builder.initial:patches,label.initial);
                }
            }
            label.initial=false;label.writes=writes;label.reads=publications;
        }
    }
    void packet(UINT kind,UINT flags,std::vector<CaptureBytes> operations) {
        if(operations.empty())builder.constant_bindings.clear();
        if(operations.empty())builder.buffer_bindings.clear();
        packet_kind=kind;operation_index=0;operation_kind=UINT_MAX;
        if(!operations.empty())std::memcpy(&operation_kind,operations.front().data(),sizeof(UINT));
        limit();if(operations.size()>capture::record_limit-commands)throw capture::Error("frame operation limit");
        if(presented)throw capture::Error("operation after captured Present input");if(kind==3)presented=true;
        commands+=UINT(operations.size());std::vector<CapturePatch> patches;std::vector<CaptureRead> reads;
        if(kind!=2)inputs(patches,reads);
        capture::Writer out;out.pod(kind);out.pod(flags);out.array(reads);builder.patches(out,patches);
        out.pod(UINT(operations.size()));for(const auto& operation:operations)out.blob(operation);
        builder.account(32+reads.size()*sizeof(CaptureRead)+patches.size()*24);packets.push_back(std::move(out.bytes));
    }
    HRESULT rearm_cpu_writers() {
        for(const auto& watch:rearm){const auto hr=rearm_title_gpu_capture(watch);if(hr!=S_OK)return FAILED(hr) ? hr:DXGI_ERROR_UNSUPPORTED;}
        rearm.clear();return S_OK;
    }
    void completed() {
        if(constant_mismatch)throw capture::Error("immutable input ingress differs from recorded input or binding proof");
        for(auto& entry:builder.used) {
            UINT64 writes=0,reads=0;capture_require(title_gpu_capture_cpu_epochs(entry.watch,writes,reads),"frame operation invalidated observation");
            if(writes!=entry.writes) {
                if((entry.constant_eligible && !entry.constant_missing &&
                    (entry.constant_reads || !builder.constant_bindings.contains(static_cast<Buffer*>(entry.object)))) ||
                    (entry.buffer_eligible && !entry.buffer_missing &&
                    (entry.buffer_reads || !builder.buffer_bindings.contains(static_cast<Buffer*>(entry.object))))) {
                    ++constant_page_changes;
                    if(constant_page_changes<=8) {
                        TitleGpuCaptureWriter writer;capture_require(title_gpu_capture_writer(entry.watch,writer),"constant page writer");
                        const auto& gpu=builder.gpu(entry.object);
                        std::fprintf(stderr,"xone-era: constant ingress verified page change object=%u allocation=%p offset=%zu bytes=%zu reads=%llu writes=%llu..%llu instruction=%p write_address=%p\n",
                            builder.ids.at(entry.object),gpu.allocation,gpu.canonical_offset,gpu.size,entry.constant_reads+entry.buffer_reads,entry.writes,writes,writer.instruction,writer.address);
                    }
                    // Keep the old epoch: the next packet must record the CPU's current canonical bytes.
                    continue;
                }
                TitleGpuCaptureWriter writer;capture_require(title_gpu_capture_writer(entry.watch,writer),"capture CPU writer origin");
                const auto& gpu=builder.gpu(entry.object);const bool texture=entry.object->vtable==texture_vtable().data();
                const auto xg=xg_module.load();
                std::fprintf(stderr,"xone-era: frame CPU change object=%u texture=%u allocation=%p offset=%zu bytes=%zu mip=%u writes=%llu..%llu packet=%u operation=%u index=%zu writer_thread=%lu worker_thread=%lu instruction=%p write_address=%p host_base=%p xg_base=%p\n",
                    builder.ids.at(entry.object),UINT(texture),gpu.allocation,gpu.canonical_offset,gpu.size,entry.first,entry.writes,writes,packet_kind,operation_kind,operation_index,
                    writer.thread,GetCurrentThreadId(),writer.instruction,writer.address,GetModuleHandleW(nullptr),xg ? xg->base():nullptr);
                if(texture){const auto& d=static_cast<Texture*>(entry.object)->layout.resource_desc;std::fprintf(stderr,"xone-era: frame CPU change texture width=%llu height=%u mips=%u format=%u\n",d.Width,d.Height,UINT(d.MipLevels),UINT(d.Format));}
                else {const auto& d=static_cast<Buffer*>(entry.object)->desc.standard;std::fprintf(stderr,"xone-era: frame CPU change buffer usage=%u bind=0x%X cpu=0x%X misc=0x%X constant_eligible=%u reads=%llu missing=%u buffer_eligible=%u buffer_reads=%llu buffer_missing=%u write=%u unverified_read=%u checkpoint=%u\n",UINT(d.Usage),d.BindFlags,d.CPUAccessFlags,d.MiscFlags,UINT(entry.constant_eligible),entry.constant_reads,UINT(entry.constant_missing),UINT(entry.buffer_eligible),entry.buffer_reads,UINT(entry.buffer_missing),UINT(entry.write),UINT(entry.unverified_read),UINT(entry.constant_valid));}
                std::fprintf(stderr,"xone-era: frame CPU writer stack");for(auto* frame:writer.stack)if(frame)std::fprintf(stderr," %p",frame);std::fprintf(stderr,"\n");
                throw capture::Error("concurrent CPU writes inside a recorded operation");
            }
            entry.clear=builder.gpu(entry.object).clear;
        }
        for(auto& [address,label]:builder.labels) {
            if(!label.watch.state) {
                UINT value=0;capture_require(copy_title_cpu_memory(&value,reinterpret_cast<void*>(std::uintptr_t(address)),4),"CPU label completion");
                if(value!=label.value)throw capture::Error("concurrent CPU label write inside a recorded operation");continue;
            }
            UINT64 writes=0,reads=0;capture_require(title_gpu_capture_cpu_epochs(label.watch,writes,reads),"label observation invalidated");
            if(writes!=label.writes)throw capture::Error("concurrent CPU writes inside a recorded label operation");
        }
        capture_require(rearm_cpu_writers(),"known CPU writer could not rearm capture observation");
    }
};
std::unique_ptr<CaptureFrame> capture_frame;
void capture_frame_operation(UINT kind,SIZE_T index) {
    if(inside_graphics_capture && capture_frame){capture_frame->operation_kind=kind;capture_frame->operation_index=index;}
}
void capture_frame_constant_input(Context* context,UINT stage,UINT slot,const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc) noexcept {
    if(!inside_graphics_capture || !capture_frame || capture_frame->builder.device!=context->device)return;
    auto* buffer=context->constants[stage][slot];if(!CaptureBuilder::small_dynamic_constant(buffer))return;
    try {
        auto& frame=*capture_frame;auto& used=frame.builder.used;
        const auto at=std::find_if(used.begin(),used.end(),[&](const auto& entry){return entry.object==buffer;});
        if(at==used.end()){frame.constant_mismatch=true;return;}
        auto& entry=*at;
        if(!frame.builder.constant_bindings.contains(buffer)){frame.constant_mismatch=true;return;}
        if(!entry.constant_eligible)return;
        const auto range=context->constant_ranges[stage][slot];const UINT64 first=UINT64(range.first)*16;
        const auto width=UINT64(buffer->desc.standard.ByteWidth);
        if(!entry.constant_valid || first>=width){entry.constant_missing=true;return;}
        const UINT64 bytes=(std::min)(width-first,range.count ? UINT64(range.count)*16:UINT64(65536));
        auto& arena=*context->device->constant_arena;
        std::lock_guard lock(arena.mutex);
        for(const auto& page:arena.pages)if(desc.BufferLocation>=page->address && desc.BufferLocation-page->address<page->capacity &&
            desc.SizeInBytes<=page->capacity-(desc.BufferLocation-page->address)) {
            if(desc.SizeInBytes!=((bytes+255)&~UINT64{255})){frame.constant_mismatch=true;return;}
            const auto* actual=page->mapped+SIZE_T(desc.BufferLocation-page->address);
            if(std::memcmp(actual,entry.constant_input.data()+SIZE_T(first),SIZE_T(bytes))) {
                if(!frame.constant_mismatch) {
                    SIZE_T different=0;while(different<bytes && actual[different]==entry.constant_input[SIZE_T(first)+different])++different;
                    std::fprintf(stderr,"xone-era: constant ingress mismatch object=%u stage=%u slot=%u first=%llu bytes=%llu different=%zu operation=%u index=%zu\n",
                        frame.builder.ids.at(buffer),stage,slot,first,bytes,different,frame.operation_kind,frame.operation_index);
                }
                frame.constant_mismatch=true;
            }
            else {++entry.constant_reads;++frame.constant_ingress_reads;}
            return;
        }
        entry.constant_missing=true;
    } catch(...) {if(capture_frame)capture_frame->constant_mismatch=true;}
}
void capture_frame_buffer_input(Context* context,TitleGpuResource& gpu) noexcept {
    if(!inside_graphics_capture || !capture_frame || capture_frame->builder.device!=context->device || gpu.size>=4096)return;
    try {
        auto& frame=*capture_frame;
        for(auto& entry:frame.builder.used)if(&frame.builder.gpu(entry.object)==&gpu) {
            if(!CaptureBuilder::small_read_buffer(entry.object))return;
            if(!frame.builder.buffer_bindings.contains(static_cast<Buffer*>(entry.object))){frame.constant_mismatch=true;return;}
            if(!entry.buffer_eligible)return;
            CaptureBytes actual;const auto hr=snapshot_title_gpu_buffer_input(gpu,actual);
            if(hr!=S_OK){entry.buffer_missing=true;return;}
            if(actual!=entry.constant_input){
                if(!frame.constant_mismatch)std::fprintf(stderr,"xone-era: buffer ingress mismatch object=%u bytes=%zu operation=%u index=%zu\n",
                    frame.builder.ids.at(entry.object),gpu.size,frame.operation_kind,frame.operation_index);
                frame.constant_mismatch=true;return;
            }
            ++entry.buffer_reads;++frame.buffer_ingress_reads;return;
        }
    } catch(...) {if(capture_frame)capture_frame->constant_mismatch=true;}
}
HRESULT capture_frame_cpu_write(const TitleGpuCaptureWatch& source) {
    if(!source.state)return S_OK; // CPU-only XMem has no pages in the graphics watch registry.
    const auto admit=[&](const TitleGpuCaptureWatch& watch,UINT64& writes,UINT64& reads) {
        if(!watch.state)return S_OK;bool shared=false;auto hr=title_gpu_capture_shared_pages(source,watch,shared);
        if(SUCCEEDED(hr) && shared)hr=title_gpu_capture_cpu_epochs(watch,writes,reads);return hr;
    };
    for(auto& entry:capture_frame->builder.used){
        bool shared=false;auto hr=title_gpu_capture_shared_pages(source,entry.watch,shared);if(FAILED(hr))return hr;
        if(shared){entry.constant_valid=false;entry.constant_eligible=false;entry.buffer_eligible=false;hr=title_gpu_capture_cpu_epochs(entry.watch,entry.writes,entry.reads);if(FAILED(hr))return hr;}
    }
    for(auto& [address,label]:capture_frame->builder.labels){const auto hr=admit(label.watch,label.writes,label.reads);if(FAILED(hr))return hr;}
    if(std::none_of(capture_frame->rearm.begin(),capture_frame->rearm.end(),[&](const auto& watch){return watch.state==source.state;}))capture_frame->rearm.push_back(source);
    return S_OK;
}
HRESULT capture_frame_publish_label(void* destination,UINT value) {
    if(!inside_graphics_capture || !capture_frame)return E_UNEXPECTED;
    auto found=capture_frame->builder.labels.find(UINT64(reinterpret_cast<std::uintptr_t>(destination)));
    if(found==capture_frame->builder.labels.end())return E_INVALIDARG;
    auto& label=found->second;
    auto hr=prepare_title_cpu_access(destination,sizeof(UINT),true);if(FAILED(hr))return hr;
    // Admit only the pages of this known CPU publication, before its store. Later writes remain observable.
    hr=capture_frame_cpu_write(label.watch);if(FAILED(hr))return hr;
    InterlockedExchange(static_cast<volatile LONG*>(destination),LONG(value));label.value=value;
    return capture_frame->rearm_cpu_writers();
}
void stop_frame_capture(const char* reason) {
    std::fprintf(stderr,"xone-era: whole-frame capture refused: %s\n",reason);
    capture_frame.reset();capture_configuration.reset();graphics_capture_requested=false;graphics_frame_capture_requested=false;
}
void capture_frame_cpu_update(GraphicsObject* resource,const RecordedCommand& command) {
    // Map admitted this known writer. Every observed alias of that physical page sees the same epoch.
    if(!inside_graphics_capture || !capture_frame)return;
    for(auto& entry:capture_frame->builder.used)if(entry.object==resource) {
        const auto hr=capture_frame_cpu_write(entry.watch);
        if(FAILED(hr)){stop_frame_capture("UpdateSubresource invalidated observation");return;}
        if(resource->vtable==buffer_vtable().data()) {
            const auto& gpu=capture_frame->builder.gpu(resource);
            const auto start=UINT64(reinterpret_cast<std::uintptr_t>(gpu.allocation))+gpu.canonical_offset+command.update_offset;
            for(auto& [address,label]:capture_frame->builder.labels)if(!label.watch.state) {
                // CPU-only labels cannot have ESRAM aliases. Update only the bytes this payload actually writes.
                for(UINT i=0;i<4;++i)if(address+i>=start && address+i-start<command.update_bytes.size())
                    reinterpret_cast<BYTE*>(&label.value)[i]=command.update_bytes[SIZE_T(address+i-start)];
            }
        }
        return;
    }
}
void capture_frame_cpu_update_end() {
    if(inside_graphics_capture && capture_frame && FAILED(capture_frame->rearm_cpu_writers()))stop_frame_capture("UpdateSubresource could not rearm capture observation");
}
void capture_frame_unrepresented(Device* device,const char* operation) {
    if(inside_graphics_capture)return;CaptureScope inside;std::lock_guard lock(capture_configuration_mutex);
    if(capture_frame && capture_frame->builder.device==device)stop_frame_capture(operation);
}
void capture_frame_boundary(Device* device) {
    if(inside_graphics_capture)return;CaptureScope inside;std::lock_guard lock(capture_configuration_mutex);
    if(capture_frame && capture_frame->builder.device==device)try {capture_frame->packet(2,0,{});}catch(const std::exception& e){stop_frame_capture(e.what());}
}
HRESULT capture_frame_immediate(Context* self,std::shared_ptr<RecordedCommand> command,std::function<HRESULT()> operation,bool preserve_batch) {
    if(inside_graphics_capture)return S_FALSE;
    return graphics_call(self->device,[&]() -> HRESULT {
        CaptureScope inside;std::lock_guard lock(capture_configuration_mutex);
        if(!capture_frame || capture_frame->builder.device!=self->device)return S_FALSE;
        try {
            if(!capture_supported_operation(command->kind))throw capture::Error("unrepresented immediate operation");
            CommandList list;list.commands.push_back(std::move(command));CurrentVersions versions;Context inherited;
            capture_frame->packet(1,0,capture_frame->builder.encode(&list,inherited,versions));
        }catch(const std::exception& e){stop_frame_capture(e.what());return S_FALSE;}
        try {const auto result=operation();if(FAILED(result))stop_frame_capture("immediate operation failed");
            else if(capture_frame)try {capture_frame->completed();}catch(const std::exception& e){stop_frame_capture(e.what());}return result;}
        catch(...) {stop_frame_capture("immediate operation raised");throw;}
    },preserve_batch);
}
void capture_frame_present_input(DxgiObject* self,Texture* source) {
    CaptureScope inside;std::lock_guard lock(capture_configuration_mutex);
    if(!capture_frame)return;
    try {
        if(capture_frame->chain.Get()!=reinterpret_cast<IUnknown*>(self) || self->guide.active() || capture_frame->info.width!=source->desc.standard.Width || capture_frame->info.height!=source->desc.standard.Height)
            throw capture::Error("frame swapchain/Guide/size changed");
        capture_frame->info.source=capture_frame->builder.object(source);capture_frame->packet(3,0,{});
    }catch(const std::exception& e){stop_frame_capture(e.what());}
}
void capture_frame_present_output(DxgiObject* self,ID3D12Resource* output) {
    CaptureScope inside;std::lock_guard lock(capture_configuration_mutex);
    if(!capture_frame)return;
    try {
        if(capture_frame->chain.Get()!=reinterpret_cast<IUnknown*>(self))throw capture::Error("frame swapchain changed");
        capture_frame->info.format=UINT(output->GetDesc().Format);capture_frame->output_hash=capture_native_frame_image(self->device,output);
    }catch(const std::exception& e){stop_frame_capture(e.what());}
}
void capture_frame_marker(DxgiObject* self,Texture* source,UINT64 value,UINT64 draws) {
    CaptureScope inside;std::lock_guard lock(capture_configuration_mutex);
    if(!capture_configuration)return;
    if(!capture_configuration->frame){if(draws>=capture_configuration->frame_draws)capture_configuration->armed=true;return;}
    try {
        if(!capture_frame) {
            if(draws<capture_configuration->frame_draws || self->guide.active())return;
            capture_require(retire_value_writes(self->device),"retire labels preceding captured frame");
            capture_frame=std::make_unique<CaptureFrame>(self,source,value);return;
        }
        auto& frame=*capture_frame;frame.limit();
        if(frame.chain.Get()!=reinterpret_cast<IUnknown*>(self) || value!=frame.info.first+1 || frame.commands<capture_configuration->commands || frame.output_hash.empty())
            throw capture::Error("incomplete frame presentation boundaries");
        frame.info.last=value;
        for(auto& [address,label]:frame.builder.labels) {
            UINT64 writes=0,reads=0;if(label.watch.state)capture_require(title_gpu_capture_cpu_epochs(label.watch,writes,reads),"label changed at Present");
            std::vector<TitleGpuCaptureSpan> spans;capture_require(snapshot_title_gpu_capture(label.memory->gpu,0,spans,4),"final label memory");
            for(auto& span:spans){frame.builder.remember_mapping(span);frame.builder.account(24+span.bytes.size());frame.builder.expected.push_back({span.region,span.offset,std::move(span.bytes)});}
        }
        for(const auto& entry:frame.builder.used) {
            UINT64 writes=0,reads=0;capture_require(title_gpu_capture_cpu_epochs(entry.watch,writes,reads),"frame observation changed at Present");
            if(entry.write || frame.builder.ids.at(entry.object)==frame.info.source) {
                if(entry.object->vtable==texture_vtable().data()) {
                    CaptureImage image{frame.builder.ids.at(entry.object),0,{}};
                    const auto hr=snapshot_title_gpu_capture_image(frame.builder.gpu(entry.object),image.hash,image.bytes,true);
                    capture_require(hr,"frame native image");if(hr==S_OK)frame.builder.images.push_back(std::move(image));
                }
                frame.builder.memory(entry.object,entry.first,frame.builder.expected);
            }
        }
        auto bytes=frame.builder.file(self->device->creation_flags,frame.packets,*capture_configuration,&frame.info,frame.output_hash);
        capture::save(capture_configuration->path,bytes);
        std::fprintf(stderr,"xone-era: whole-frame capture complete packets=%zu commands=%u bytes=%zu presents=%llu..%llu constant_ingress_reads=%llu constant_page_changes=%llu constant_unused_bindings=%llu buffer_ingress_reads=%llu\n",frame.packets.size(),frame.commands,bytes.size(),frame.info.first,frame.info.last,frame.constant_ingress_reads,frame.constant_page_changes,frame.constant_unused_bindings,frame.buffer_ingress_reads);
        capture_frame.reset();capture_configuration.reset();graphics_capture_requested=false;graphics_frame_capture_requested=false;
    }catch(const std::exception& e){stop_frame_capture(e.what());}
}
HRESULT capture_command_list(Context* self,CommandList* list,const std::shared_ptr<Context>& inherited,const std::shared_ptr<CurrentVersions>& versions) {
    if(inside_graphics_capture || !self->device->legacy)return S_FALSE;
    std::unique_lock configuration(capture_configuration_mutex);
    if(capture_configuration && capture_configuration->frame) {
        if(!capture_frame)return S_FALSE;configuration.unlock();
        return graphics_call(self->device,[&]() -> HRESULT {
            CaptureScope inside;std::lock_guard lock(capture_configuration_mutex);
            if(!capture_frame || capture_frame->builder.device!=self->device)return S_FALSE;
            try {capture_frame->packet(0,list->context_flags,capture_frame->builder.encode(list,*inherited,*versions));}
            catch(const std::exception& e){stop_frame_capture(e.what());return S_FALSE;}
            try {const auto result=execute_command_list(self,list,*inherited,*versions);if(FAILED(result))stop_frame_capture("command list failed");
                else if(capture_frame)try {capture_frame->completed();}catch(const std::exception& e){stop_frame_capture(e.what());}return result;}
            catch(...) {stop_frame_capture("command list raised");throw;}
        },true);
    }
    if(!capture_configuration || !capture_configuration->armed || list->commands.size()<capture_configuration->commands)return S_FALSE;
    for(const auto& command:list->commands)if(!capture_supported_operation(command->kind))return S_FALSE;
    const auto provenance=*capture_configuration;const auto path=provenance.path;configuration.unlock();
    return graphics_call(self->device,[&]() -> HRESULT {
        struct Inside {Inside(){inside_graphics_capture=true;}~Inside(){inside_graphics_capture=false;}} inside;
        bool executed=false;HRESULT execution_result=E_FAIL;
        try {
            finish_draw_batch(self);retire_graphics_submissions(self->device,true);
            CaptureBuilder builder(self->device);auto commands=builder.encode(list,*inherited,*versions);
            // Reading preimages and checks is opt-in capture overhead, never replay timing.
            for(const auto& entry:builder.used)builder.memory(entry.object,entry.first,builder.initial);
            executed=true;execution_result=execute_command_list(self,list,*inherited,*versions);capture_require(execution_result,"captured command list");
            finish_draw_batch(self);retire_graphics_submissions(self->device,true);
            for(const auto& entry:builder.used)if(entry.write && entry.object->vtable==texture_vtable().data()) {
                CaptureImage image{builder.ids.at(entry.object),0,{}};const auto hr=snapshot_title_gpu_capture_image(builder.gpu(entry.object),image.hash,image.bytes,true);
                capture_require(hr,"capture native output image");if(hr==S_OK)builder.images.push_back(std::move(image));
            }
            for(const auto& entry:builder.used)if(entry.write)builder.memory(entry.object,0,builder.expected);
            if(builder.expected.empty())throw capture::Error("capture has no GPU output to verify");
            auto bytes=builder.file(self->device->creation_flags,commands,provenance);capture::save(path,bytes);
            std::fprintf(stderr,"xone-era: graphics capture complete commands=%zu objects=%zu bytes=%zu scope=command_stream\n",commands.size(),builder.objects.size(),bytes.size());
            std::lock_guard lock(capture_configuration_mutex);capture_configuration.reset();graphics_capture_requested=false;return S_OK;
        } catch(const std::exception& error) {
            std::lock_guard lock(capture_configuration_mutex);
            if(capture_configuration) {
                std::fprintf(stderr,"xone-era: graphics capture refused: %s\n",error.what());
                // A bounded diagnostic cannot repeatedly stall the title on an unsupported workload.
                if(++capture_configuration->observations>=16 || executed || std::strstr(error.what(),"budget") || std::strstr(error.what(),"1 GiB")) {
                    capture_configuration.reset();graphics_capture_requested=false;std::fprintf(stderr,"xone-era: graphics capture stopped without a usable recording\n");
                }
            }
            // A failed diagnostic never turns an incomplete recording into a usable capture.
            if(executed)return execution_result;return S_FALSE;
        }
    });
}
}

HRESULT configure_graphics_capture(const std::wstring& path,UINT minimum_frame_draws,UINT minimum_commands,const std::string& title_sha256,const std::wstring& original_combase,bool whole_frame) try {
    if(path.empty() || !minimum_commands || minimum_commands>capture::record_limit)return E_INVALIDARG;
    const auto file=detail::file_path(path);
    if(std::filesystem::exists(file) || std::filesystem::exists(std::filesystem::path(file.wstring()+L".pending")))return HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
    if(!std::filesystem::is_directory(file.parent_path()))return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    std::lock_guard lock(capture_configuration_mutex);
    if(capture_configuration)return HRESULT_FROM_WIN32(ERROR_BUSY);
    std::array<wchar_t,32768> executable{};const auto count=GetModuleFileNameW(nullptr,executable.data(),DWORD(executable.size()));if(!count || count>=executable.size())return E_FAIL;
    auto pending=std::make_unique<CaptureConfig>();auto& config=*pending;
    config.path=file.wstring();config.frame_draws=minimum_frame_draws;config.commands=minimum_commands;config.frame=whole_frame;config.armed=!whole_frame && minimum_frame_draws==0;
    config.title_hash=title_sha256;config.abi_hash=original_combase.empty() ? std::string{}:capture::file_digest(original_combase);config.runtime_hash=capture::file_digest(executable.data());
    capture_configuration=std::move(pending);graphics_capture_draws=0;graphics_capture_requested=true;graphics_frame_capture_requested=whole_frame;return S_OK;
} catch(...){return E_FAIL;}

namespace {
struct CaptureDocument {
    CaptureBytes storage;
    UINT schema=0,flags=0;
    CaptureFrameInfo frame;
    std::string frame_output_hash;
    std::string title_hash,abi_hash,xg_hash,capture_runtime_hash;
    std::vector<CaptureRegion> regions;
    std::vector<CaptureMapping> mappings;
    struct Patch {UINT64 region,offset;std::span<const std::uint8_t> bytes;};
    std::vector<Patch> initial,expected;
    std::vector<CaptureImage> images;
    std::vector<std::span<const std::uint8_t>> objects,commands;
    struct Packet {UINT kind,flags;std::vector<CaptureRead> reads;std::vector<Patch> patches;std::vector<std::span<const std::uint8_t>> commands;};
    std::vector<Packet> packets;
    bool whole_frame() const {return schema>=6 && schema<=9;}
    void range(UINT64 identity,UINT64 offset,UINT64 bytes) const {
        const auto& parent=region(identity);
        if(!bytes || offset>parent.size || bytes>parent.size-offset)throw capture::Error("invalid capture memory range");
        for(UINT64 cursor=offset;cursor<offset+bytes;) {
            const CaptureMapping* covering=nullptr;for(const auto& m:mappings)if(m.region==identity && cursor>=m.offset && cursor-m.offset<m.bytes){covering=&m;break;}
            if(!covering)throw capture::Error("capture touches an uncommitted range");cursor=(std::min)(offset+bytes,covering->offset+covering->bytes);
        }
    }
    const CaptureRegion& region(UINT64 address) const {
        for(const auto& r:regions)if(r.address==address)return r;
        throw capture::Error("capture references an unknown region");
    }
    void address(UINT64 pointer,UINT64 bytes) const {
        for(const auto& r:regions)if(pointer>=r.address && pointer-r.address<r.size && bytes<=r.size-(pointer-r.address))return;
        throw capture::Error("capture pointer escapes its owned regions");
    }
    explicit CaptureDocument(const std::wstring& path):storage(capture::load(path)) {
        capture::Reader in{storage};const auto scope=in.string(64);schema=in.pod<UINT>();
        if(!((scope=="era_command_stream" && (schema==4 || schema==5)) || (scope=="era_frame_stream" && whole_frame())))throw capture::Error("unsupported capture scope/schema");
        flags=in.pod<UINT>();if(flags!=0x04000000)throw capture::Error("unsupported captured device profile");
        title_hash=in.string(64);abi_hash=in.string(64);xg_hash=in.string(64);capture_runtime_hash=in.string(64);
        for(const auto* hash:{&title_hash,&abi_hash,&xg_hash,&capture_runtime_hash})if(!hash->empty() && (hash->size()!=64 || hash->find_first_not_of("0123456789abcdef")!=std::string::npos))throw capture::Error("invalid capture provenance hash");
        if(whole_frame()) {
            frame=in.pod<CaptureFrameInfo>();frame_output_hash=in.string(64);
            if(!frame.first || frame.first==UINT64_MAX || frame.last!=frame.first+1 || !frame.source || !frame.width || !frame.height ||
                frame.width>16384 || frame.height>16384 || UINT64(frame.width)*frame.height*8>capture::byte_limit || frame.display>1 || frame.reserved ||
                frame_output_hash.size()!=64 || frame_output_hash.find_first_not_of("0123456789abcdef")!=std::string::npos)throw capture::Error("invalid whole-frame boundaries/description");
        }
        const auto count=[&] {const auto n=in.pod<UINT>();if(n>capture::record_limit)throw capture::Error("capture record count exceeds limit");return n;};
        for(UINT n=count();n--;) {
            const auto r=in.pod<CaptureRegion>();
            const UINT64 limit=(r.flags&1) ? UINT64{1}<<40:UINT64_MAX;
            if(r.address<65536 || r.address%65536 || !r.size || r.size%65536 || r.address>=limit || r.size>limit-r.address || r.flags>7)
                throw capture::Error("invalid capture region");
            if(r.reserved)throw capture::Error("invalid capture region reserved bits");
            for(const auto& other:regions)if(r.address<other.address+other.size && other.address<r.address+r.size)throw capture::Error("overlapping capture regions");
            regions.push_back(r);
        }
        UINT64 committed=0;
        for(UINT n=count();n--;) {
            const auto m=in.pod<CaptureMapping>();const auto& r=region(m.region);
            if(m.reserved || m.offset%65536 || !m.bytes || m.bytes%65536 || m.offset>r.size || m.bytes>r.size-m.offset ||
                (m.esram!=UINT_MAX && (m.esram>=512 || m.bytes!=65536)))throw capture::Error("invalid capture mapping");
            if(!(r.flags&1) && (!(r.flags&2) || m.offset || m.bytes!=r.size || m.esram!=UINT_MAX))throw capture::Error("invalid CPU allocation mapping");
            if(m.bytes>capture::byte_limit-committed)throw capture::Error("capture commits more than 1 GiB");committed+=m.bytes;
            for(const auto& other:mappings)if(m.region==other.region && m.offset<other.offset+other.bytes && other.offset<m.offset+m.bytes)throw capture::Error("overlapping capture mappings");
            mappings.push_back(m);
        }
        const auto patches=[&](auto& destination) {
            for(UINT n=count();n--;) {const auto r=in.pod<UINT64>(),offset=in.pod<UINT64>();auto bytes=in.blob();const auto& parent=region(r);
                if(bytes.empty() || offset>parent.size || bytes.size()>parent.size-offset)throw capture::Error("invalid capture memory patch");
                for(UINT64 cursor=offset;cursor<offset+bytes.size();) {
                    const CaptureMapping* covering=nullptr;for(const auto& m:mappings)if(m.region==r && cursor>=m.offset && cursor-m.offset<m.bytes){covering=&m;break;}
                    if(!covering)throw capture::Error("capture patch touches an uncommitted range");cursor=(std::min)(offset+UINT64(bytes.size()),covering->offset+covering->bytes);
                }
                destination.push_back({r,offset,bytes});}
        };
        patches(initial);
        for(UINT n=count();n--;)objects.push_back(in.blob());
        if(!whole_frame())for(UINT n=count();n--;)commands.push_back(in.blob());
        else {
            UINT operations=0;
            for(UINT n=count();n--;) {
                capture::Reader packet{in.blob()};Packet p;p.kind=packet.pod<UINT>();p.flags=packet.pod<UINT>();
                p.reads=packet.array<CaptureRead>();for(const auto& read:p.reads)range(read.region,read.offset,read.bytes);
                const auto patch_count=packet.pod<UINT>();if(patch_count>capture::record_limit)throw capture::Error("frame patch count limit");
                for(UINT i=0;i<patch_count;++i){const auto identity=packet.pod<UINT64>(),offset=packet.pod<UINT64>();auto bytes=packet.blob();range(identity,offset,bytes.size());p.patches.push_back({identity,offset,bytes});}
                const auto operation_count=packet.pod<UINT>();if(operation_count>capture::record_limit-operations)throw capture::Error("frame operation count limit");operations+=operation_count;
                for(UINT i=0;i<operation_count;++i)p.commands.push_back(packet.blob());packet.end();
                if(p.kind>3 || (p.kind!=0 && p.flags) || (p.kind==1 && operation_count!=1) || (p.kind==0 && !operation_count) ||
                    (p.kind>=2 && operation_count) || (p.kind==2 && (!p.reads.empty() || !p.patches.empty())) || (p.kind==3 && n))throw capture::Error("invalid frame packet order/shape");
                packets.push_back(std::move(p));
            }
            if(!operations || packets.empty() || packets.back().kind!=3 || frame.source>objects.size())throw capture::Error("incomplete captured frame");
        }
        patches(expected);
        for(UINT n=count();n--;) {
            CaptureImage image{in.pod<UINT>(),in.pod<UINT64>(),in.string(64)};
            if(!image.object || image.object>objects.size() || !image.bytes || image.bytes>capture::byte_limit || image.hash.size()!=64 || image.hash.find_first_not_of("0123456789abcdef")!=std::string::npos)throw capture::Error("invalid captured image check");
            images.push_back(std::move(image));
        }in.end();
        if(objects.empty() || (commands.empty() && packets.empty()) || expected.empty())throw capture::Error("capture has no verifiable graphics workload");
    }
};
struct CaptureMemory {
    const CaptureDocument& document;
    struct Allocation {CaptureRegion source;void* address;};
    std::vector<Allocation> allocated;
    void* address(UINT64 pointer,UINT64 bytes) const {
        document.address(pointer,bytes);
        for(const auto& r:allocated)if(pointer>=r.source.address && pointer-r.source.address<r.source.size)
            return static_cast<BYTE*>(r.address)+SIZE_T(pointer-r.source.address);
        throw capture::Error("capture region was not allocated");
    }
    explicit CaptureMemory(const CaptureDocument& value):document(value) {
        try {
            for(const auto& r:document.regions) {
                TitleGpuCaptureSpan region;region.region=r.address;region.region_bytes=r.size;region.attributes=r.attributes;
                region.graphics=(r.flags&1)!=0;region.xmem=(r.flags&2)!=0;region.host_shadow=(r.flags&4)!=0;
                auto* actual=allocate_title_gpu_capture_region(region);
                if(!actual)throw capture::Error("cannot allocate capture region");
                allocated.push_back({r,actual});
            }
            auto allocate=reinterpret_cast<void*(WINAPI*)(void*,SIZE_T,DWORD,DWORD)>(resolve_kernelx({"kernelx.dll","VirtualAlloc",0}));
            if(!allocate)throw capture::Error("capture memory adapter unavailable");
            for(const auto& m:document.mappings) {
                if(!(document.region(m.region).flags&1))continue; // CPU XMem allocations are already committed by their owner.
                auto* target=address(m.region+m.offset,m.bytes);
                if(m.esram==UINT_MAX) {if(!allocate(target,SIZE_T(m.bytes),0x30001000,PAGE_READWRITE))throw capture::Error("capture DDR commit failed");}
                else capture_require(map_title_esram(1,target,1,&m.esram),"capture ESRAM map");
            }
        } catch(...) {release();throw;}
    }
    void release() {
        auto free_virtual=reinterpret_cast<BOOL(WINAPI*)(void*,SIZE_T,DWORD)>(resolve_kernelx({"kernelx.dll","VirtualFree",0}));
        auto free_xmem=reinterpret_cast<void(WINAPI*)(void*,UINT64)>(resolve_kernelx({"kernelx.dll","XMemFreeDefault",0}));
        for(auto at=allocated.rbegin();at!=allocated.rend();++at) {
            if(at->source.flags&2)free_xmem(at->address,at->source.attributes);
            else free_virtual(at->address,0,MEM_RELEASE);
        }
        allocated.clear();
    }
    ~CaptureMemory(){release();}
    void restore() {
        for(const auto& p:document.initial) {auto* destination=address(p.region+p.offset,p.bytes.size());
            capture_require(prepare_title_cpu_access(destination,p.bytes.size(),false),"inspect capture input");
            CaptureBytes prior(p.bytes.size());capture_require(copy_title_cpu_memory(prior.data(),destination,prior.size()),"read capture input");
            if(std::equal(prior.begin(),prior.end(),p.bytes.begin()))continue;
            capture_require(prepare_title_cpu_access(destination,p.bytes.size(),true),"restore capture input");
            capture_require(copy_title_cpu_memory(destination,p.bytes.data(),p.bytes.size()),"restore capture bytes");}
    }
    void apply(const CaptureDocument::Packet& packet) {
        for(const auto& read:packet.reads)capture_require(prepare_title_cpu_access(address(read.region+read.offset,read.bytes),SIZE_T(read.bytes),false),"replay CPU publication");
        for(const auto& patch:packet.patches) {
            auto* target=address(patch.region+patch.offset,patch.bytes.size());
            capture_require(prepare_title_cpu_access(target,patch.bytes.size(),true),"replay CPU write access");
            capture_require(copy_title_cpu_memory(target,patch.bytes.data(),patch.bytes.size()),"replay CPU publication bytes");
        }
    }
    std::string verify() {
        detail::Sha256 digest;
        for(const auto& p:document.expected) {
            auto* source=address(p.region+p.offset,p.bytes.size());capture_require(prepare_title_cpu_access(source,p.bytes.size(),false),"publish replay output");
            CaptureBytes actual(p.bytes.size());capture_require(copy_title_cpu_memory(actual.data(),source,actual.size()),"read replay output");
            if(!std::equal(actual.begin(),actual.end(),p.bytes.begin()))throw capture::Error("replay output image/memory mismatch");digest.update(actual);
        }
        return digest.finish();
    }
};
struct CaptureObjects {
    Device* device;const CaptureDocument& document;CaptureMemory& memory;
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> objects{1};
    std::vector<CaptureObject> kinds{CaptureObject::buffer};
    std::vector<std::pair<Texture*,TitleGpuClearState>> initial_clears;
    std::vector<std::pair<BufferView*,FLOAT>> initial_lods;
    CaptureObjects(Device* d,const CaptureDocument& f,CaptureMemory& m):device(d),document(f),memory(m) {}
    template<class T> T* get(UINT id) const {
        if(!id)return nullptr;if(id>=objects.size())throw capture::Error("capture object reference is not backwards");
        CaptureObject expected;
        if constexpr(std::is_same_v<T,Buffer>)expected=CaptureObject::buffer;
        else if constexpr(std::is_same_v<T,Texture>)expected=CaptureObject::texture;
        else if constexpr(std::is_same_v<T,Shader>)expected=CaptureObject::shader;
        else if constexpr(std::is_same_v<T,InputLayout>)expected=CaptureObject::layout;
        else if constexpr(std::is_same_v<T,RasterState>)expected=CaptureObject::raster;
        else if constexpr(std::is_same_v<T,DepthState>)expected=CaptureObject::depth;
        else if constexpr(std::is_same_v<T,BlendState>)expected=CaptureObject::blend;
        else if constexpr(std::is_same_v<T,Sampler>)expected=CaptureObject::sampler;
        else if constexpr(std::is_same_v<T,BufferView>)expected=CaptureObject::view;
        else {if(kinds[id]!=CaptureObject::buffer && kinds[id]!=CaptureObject::texture)throw capture::Error("capture reference is not a resource");return reinterpret_cast<T*>(objects[id].Get());}
        if(kinds[id]!=expected)throw capture::Error("capture object type mismatch");return reinterpret_cast<T*>(objects[id].Get());
    }
    void load() {
        for(auto object_bytes:document.objects) {
            capture::Reader in{object_bytes};const auto kind=in.pod<CaptureObject>();void* raw=nullptr;HRESULT hr=E_INVALIDARG;
            switch(kind) {
            case CaptureObject::buffer: {
                auto desc=in.pod<LegacyBufferDesc>();const auto address=in.pod<UINT64>();document.address(address,desc.standard.ByteWidth);
                const auto borrowed=in.pod<UINT>(),deferred=in.pod<UINT>();if(borrowed>1 || deferred>1)throw capture::Error("invalid captured buffer ownership");
                hr=create_buffer(device,&desc,nullptr,&raw,memory.address(address,desc.standard.ByteWidth),false,true);
                if(SUCCEEDED(hr)) {auto* buffer=static_cast<Buffer*>(raw);buffer->borrowed=borrowed!=0;
                    if(!deferred)hr=realize_title_gpu_buffer(buffer->gpu);
                    else if(!buffer->gpu.deferred_native)throw capture::Error("captured deferred buffer could not be reconstructed");
                }break;
            }
            case CaptureObject::texture: {
                const auto dimension=in.pod<UINT>();const auto bytes=in.pod<UINT64>();
                LegacyTexture2DDesc desc{};LegacyTexture3DDesc volume{};D3D11_TEXTURE1D_DESC line{};
                if(dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D)desc=in.pod<LegacyTexture2DDesc>();
                else if(dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D)volume=in.pod<LegacyTexture3DDesc>();
                else if(dimension==D3D12_RESOURCE_DIMENSION_TEXTURE1D)line=in.pod<D3D11_TEXTURE1D_DESC>();
                else throw capture::Error("invalid captured texture dimension");
                const auto tile=in.pod<UINT>(),streaming=in.pod<UINT>();const auto address=in.pod<UINT64>();
                const auto depth=in.pod<UINT32>();const auto stencil=in.pod<UINT>(),known=in.pod<UINT>();
                if(streaming>1 || stencil>255 || known>3)throw capture::Error("invalid captured texture state");
                auto* placement=memory.address(address,bytes);
                if(dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                    TitleTextureLayout layout;capture_require(create_xg_texture_layout(desc.standard.Width,desc.standard.Height,desc.standard.MipLevels,desc.standard.ArraySize,
                        desc.standard.Format,tile,layout,desc.standard.BindFlags,desc.standard.SampleDesc.Count),"replay texture layout");
                    if(layout.bytes!=bytes)throw capture::Error("captured texture layout size changed");layout.streaming=streaming!=0;hr=make_texture2d(device,desc,layout,placement,&raw);
                } else if(dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
                    auto placement_desc=volume;
                    // ESRAM residency is restored from mappings; its creation hint must not allocate another alias.
                    if(placement_desc.standard.MiscFlags==0x20000){placement_desc.standard.MiscFlags=0;placement_desc.extension={};}
                    hr=create_texture3d<65>(device,&placement_desc,nullptr,tile,0,placement,&raw);
                    if(SUCCEEDED(hr))static_cast<Texture*>(raw)->volume_desc=volume;
                } else hr=create_texture1d(device,&line,nullptr,&raw,placement);
                if(SUCCEEDED(hr)) {
                    auto* texture=static_cast<Texture*>(raw);
                    if(texture->layout.bytes!=bytes || texture->layout.streaming!=(streaming!=0)) {texture_release(texture);raw=nullptr;throw capture::Error("captured texture layout changed");}
                    texture->gpu.clear.depth=depth;texture->gpu.clear.stencil=UINT8(stencil);texture->gpu.clear.known=UINT8(known);
                    initial_clears.emplace_back(texture,texture->gpu.clear);
                }break;
            }
            case CaptureObject::shader: {
                const auto stage=in.pod<UINT>();auto code=in.blob(16u<<20);
                switch(stage){case 0:hr=device_create_shader<0>(device,code.data(),code.size(),nullptr,&raw);break;case 1:hr=device_create_shader<1>(device,code.data(),code.size(),nullptr,&raw);break;
                case 2:hr=device_create_shader<2>(device,code.data(),code.size(),nullptr,&raw);break;case 5:hr=device_create_shader<5>(device,code.data(),code.size(),nullptr,&raw);break;default:throw capture::Error("invalid captured shader stage");}break;
            }
            case CaptureObject::layout: {
                const auto count=in.pod<UINT>();if(count>32)throw capture::Error("too many captured input elements");
                std::vector<std::string> names;std::vector<D3D12_INPUT_ELEMENT_DESC> elements;names.reserve(count);elements.reserve(count);
                for(UINT i=0;i<count;++i){names.push_back(in.string(256));auto element=in.pod<D3D12_INPUT_ELEMENT_DESC>();if(element.SemanticName)throw capture::Error("capture contains a host pointer");elements.push_back(element);}
                for(UINT i=0;i<count;++i)elements[i].SemanticName=names[i].c_str();auto code=in.blob(16u<<20);auto signature=in.blob(1u<<20);
                hr=device_create_input_layout(device,elements.data(),count,code.data(),code.size(),&raw);
                if(SUCCEEDED(hr) && !std::equal(signature.begin(),signature.end(),static_cast<InputLayout*>(raw)->signature.begin(),static_cast<InputLayout*>(raw)->signature.end())) {
                    reinterpret_cast<IUnknown*>(raw)->Release();raw=nullptr;throw capture::Error("input layout signature changed during replay");
                }break;
            }
            case CaptureObject::raster:{auto desc=in.pod<D3D11_RASTERIZER_DESC>();hr=device_create_raster_state(device,&desc,&raw);break;}
            case CaptureObject::depth:{auto desc=in.pod<D3D12_DEPTH_STENCIL_DESC>();hr=device_create_depth_state(device,&desc,&raw);break;}
            case CaptureObject::blend:{auto desc=in.pod<D3D11_BLEND_DESC>();hr=device_create_blend_state(device,&desc,&raw);break;}
            case CaptureObject::sampler:{auto desc=in.pod<D3D12_SAMPLER_DESC>();auto extended=in.pod<std::array<UINT32,4>>();hr=create_sampler(device,&desc,&raw,&extended);break;}
            case CaptureObject::view: {
                const auto type=in.pod<UINT>();auto* resource=get<GraphicsObject>(in.pod<UINT>());if(!resource)throw capture::Error("captured view has no resource");
                const auto no_counter=[&]{if(document.schema>=8 && in.pod<UINT>())throw capture::Error("counter on an incompatible captured view");};
                switch(type) {
                case 0:{auto desc=in.pod<D3D11_RENDER_TARGET_VIEW_DESC>();no_counter();hr=device_create_rtv(device,resource,&desc,&raw);break;}
                case 1:{auto desc=in.pod<D3D11_DEPTH_STENCIL_VIEW_DESC>();no_counter();hr=device_create_dsv(device,resource,&desc,&raw);break;}
                case 2:{auto desc=in.pod<D3D11_SHADER_RESOURCE_VIEW_DESC>();auto native=in.pod<D3D12_SHADER_RESOURCE_VIEW_DESC>();no_counter();hr=create_srv(device,resource,&desc,&raw);
                    if(SUCCEEDED(hr) && resource->vtable==texture_vtable().data()) {
                        auto* view=static_cast<BufferView*>(raw);UINT first=0;auto* requested=srv_mip_clamp(native,first);auto* clamp=srv_mip_clamp(view->native_srv,first);
                        if(requested && clamp){if(!std::isfinite(*requested) || *requested<0)throw capture::Error("invalid captured LOD");*clamp=*requested;
                            device->d3d12->CreateShaderResourceView(static_cast<Texture*>(resource)->gpu.resource,&view->native_srv,view->host);view->applied_min_lod=*clamp;
                            initial_lods.emplace_back(view,*clamp);}
                    }break;}
                case 3:{auto desc=in.pod<D3D11_UNORDERED_ACCESS_VIEW_DESC>();Buffer* counter=nullptr;
                    if(document.schema>=8) {
                        counter=get<Buffer>(in.pod<UINT>());
                        const bool needs_counter=resource->vtable==buffer_vtable().data() && (desc.Buffer.Flags&(D3D11_BUFFER_UAV_FLAG_APPEND|D3D11_BUFFER_UAV_FLAG_COUNTER));
                        if(needs_counter!=(counter!=nullptr))throw capture::Error("captured UAV counter binding missing or unexpected");
                    }
                    hr=create_uav(device,resource,&desc,&raw,counter);break;}
                default:throw capture::Error("invalid captured view type");}break;
            }
            default:throw capture::Error("unknown capture object type");
            }
            Microsoft::WRL::ComPtr<IUnknown> owner;owner.Attach(reinterpret_cast<IUnknown*>(raw));
            capture_require(hr,("replay object "+std::to_string(objects.size())+" kind "+std::to_string(UINT(kind))).c_str());if(!owner)throw capture::Error("replay object creation returned null");
            in.end();objects.push_back(std::move(owner));kinds.push_back(kind);
        }
    }
    template<class T> void field(capture::Reader& in,T*& target) {target=get<T>(in.pod<UINT>());if(target)add_ref(target);}
    template<class T,std::size_t N> void slots(capture::Reader& in,std::array<T*,N>& values) {for(auto*& value:values)field(in,value);}
    std::unique_ptr<Context> state(std::span<const std::uint8_t> bytes) {
        capture::Reader in{bytes};auto state=std::make_unique<Context>();auto& s=*state;s.device=device;s.deferred_set.set();
        const auto topology=in.pod<UINT64>();std::memcpy(s.inline_state.data()+0x170-32,&topology,sizeof topology);s.inline_state[0x370]|=2;
        s.creation_flags=in.pod<UINT>();s.viewports=in.pod<decltype(s.viewports)>();s.viewport_count=in.pod<UINT>();s.scissors=in.pod<decltype(s.scissors)>();s.scissor_count=in.pod<UINT>();
        if(s.viewport_count>s.viewports.size() || s.scissor_count>s.scissors.size())throw capture::Error("invalid captured viewport/scissor count");
        s.stencil_reference=in.pod<UINT>();s.sample_mask=in.pod<UINT>();s.blend_factor=in.pod<decltype(s.blend_factor)>();
        slots(in,s.render_targets);field(in,s.depth_target);field(in,s.raster_state);field(in,s.depth_state);field(in,s.blend_state);
        slots(in,s.shaders);field(in,s.compute_shader);field(in,s.input_layout);
        for(UINT stage=0;stage<3;++stage)if(s.shaders[stage] && s.shaders[stage]->stage!=stage)throw capture::Error("captured shader stage mismatch");
        if(s.compute_shader && s.compute_shader->stage!=5)throw capture::Error("captured compute stage mismatch");
        slots(in,s.compute_samplers);slots(in,s.pixel_samplers);slots(in,s.vertex_samplers);slots(in,s.geometry_samplers);slots(in,s.compute_uavs);slots(in,s.pixel_uavs);
        for(auto& stage:s.shader_resources)slots(in,stage);for(auto& stage:s.constants)slots(in,stage);
        s.constant_ranges=in.pod<decltype(s.constant_ranges)>();slots(in,s.vertex_buffers);s.vertex_strides=in.pod<decltype(s.vertex_strides)>();s.vertex_offsets=in.pod<decltype(s.vertex_offsets)>();
        field(in,s.index_buffer);s.index_format=in.pod<DXGI_FORMAT>();s.index_offset=in.pod<UINT>();in.end();
        for(UINT i=0;i<s.render_targets.size();++i)if(s.render_targets[i])s.rtv_bound_mask|=1u<<i;
        for(UINT i=0;i<s.vertex_buffers.size();++i)if(s.vertex_buffers[i])s.vb_bound_mask|=1u<<i;
        for(UINT stage=0;stage<6;++stage) {
            for(UINT i=0;i<s.shader_resources[stage].size();++i)if(s.shader_resources[stage][i])s.srv_bound_mask[stage][i/64]|=UINT64{1}<<(i%64);
            for(UINT i=0;i<s.constants[stage].size();++i)if(s.constants[stage][i])s.cb_bound_mask[stage]|=UINT16(1u<<i);
        }
        const auto sampler_mask=[](const auto& slots){UINT mask=0;for(UINT i=0;i<slots.size();++i)if(slots[i])mask|=1u<<i;return mask;};
        s.cs_sampler_mask=UINT16(sampler_mask(s.compute_samplers));s.ps_sampler_mask=UINT16(sampler_mask(s.pixel_samplers));s.vs_sampler_mask=UINT16(sampler_mask(s.vertex_samplers));s.gs_sampler_mask=UINT16(sampler_mask(s.geometry_samplers));
        for(UINT i=0;i<s.compute_uavs.size();++i)if(s.compute_uavs[i])s.cs_uav_mask|=UINT64{1}<<i;
        for(UINT i=0;i<s.pixel_uavs.size();++i)if(s.pixel_uavs[i])s.ps_uav_mask|=1u<<i;
        return state;
    }
    std::unique_ptr<CommandList> command_list(const std::vector<std::span<const std::uint8_t>>& commands,UINT flags=0) {
        auto list=std::make_unique<CommandList>();list->device=device;list->vtable=command_list_vtable().data();list->flags=1;list->refcount=0;retain_device(device);
        list->context_flags=flags;
        for(auto bytes:commands) {
            capture::Reader in{bytes};auto command=std::make_shared<RecordedCommand>();const auto kind=in.pod<UINT>();
            if(!capture_supported_operation(kind) || (document.schema==4 && !capture_draw_operation(kind)))throw capture::Error("unsupported captured operation");
            command->kind=RecordedCommand::Kind(kind);
            if(capture_draw_operation(kind)) {
                command->count=in.pod<UINT>();command->first=in.pod<UINT>();command->base=in.pod<INT>();command->instances=in.pod<UINT>();command->first_instance=in.pod<UINT>();
                command->indirect_buffer=reinterpret_cast<IUnknown*>(get<Buffer>(in.pod<UINT>()));command->indirect_offset=in.pod<UINT>();command->state=state(in.blob(1u<<20));
            } else if(kind==RecordedCommand::copy_structure_count) {
                auto* target=get<Buffer>(in.pod<UINT>());command->update_offset=in.pod<UINT>();auto* view=get<BufferView>(in.pod<UINT>());
                if(!target || !view || view->view_type!=3 || !view->counter_buffer || target->borrowed ||
                    command->update_offset>target->desc.standard.ByteWidth || target->desc.standard.ByteWidth-command->update_offset<4)
                    throw capture::Error("invalid captured structure count destination or source");
                command->update_resource=reinterpret_cast<IUnknown*>(target);command->view=view;view_add_ref(view);
            } else if(kind==RecordedCommand::gpu_event) {
                command->count=in.pod<UINT>();
                if(command->count!=0x407 && command->count!=0x80000001u)throw capture::Error("unsupported captured GPU event");
            } else if(kind==RecordedCommand::gpu_wait || kind==RecordedCommand::cache_flush) {
                if(document.schema<9)throw capture::Error("GPU waits and cache flushes require frame schema 9 or later");
                if(kind==RecordedCommand::cache_flush) {
                    command->count=in.pod<UINT>();
                    if(command->count && command->count!=0x400000 && command->count!=0x80c00000u)throw capture::Error("unsupported captured cache flush");
                }
            } else if(kind==RecordedCommand::write_value) {
                if(document.schema<7)throw capture::Error("labels require frame schema 7 or later");
                const auto address=in.pod<UINT64>();if(address&3)throw capture::Error("unaligned captured label");
                document.address(address,4);bool committed=false;
                for(const auto& region:document.regions)if(address>=region.address && address-region.address<region.size){document.range(region.address,address-region.address,4);committed=true;break;}
                if(!committed)throw capture::Error("uncommitted captured label");
                command->destination=memory.address(address,4);command->count=in.pod<UINT>();
                command->destination_owner=CaptureLabelMemory::retain(device,command->destination);
            } else if(kind==RecordedCommand::update) {
                auto* target=get<GraphicsObject>(in.pod<UINT>());if(!target)throw capture::Error("captured update has no resource");
                command->update_resource=reinterpret_cast<IUnknown*>(target);command->update_subresource=in.pod<UINT>();command->update_offset=in.pod<UINT>();
                command->update_row_pitch=in.pod<UINT>();command->update_slice_pitch=in.pod<UINT>();const auto data=in.blob(capture::byte_limit);
                if(target->vtable==buffer_vtable().data()) {
                    const auto& desc=static_cast<Buffer*>(target)->desc.standard;
                    if(desc.Usage!=D3D11_USAGE_DEFAULT || (desc.BindFlags&D3D11_BIND_DEPTH_STENCIL) || command->update_subresource || command->update_offset>desc.ByteWidth ||
                        data.empty() || data.size()>desc.ByteWidth-command->update_offset ||
                        (command->update_row_pitch && command->update_row_pitch!=data.size()) ||
                        (command->update_slice_pitch && command->update_slice_pitch!=data.size()) ||
                        ((desc.BindFlags&D3D11_BIND_CONSTANT_BUFFER) && (command->update_offset || data.size()!=desc.ByteWidth)))throw capture::Error("invalid captured buffer update range");
                } else {
                    auto* texture=static_cast<Texture*>(target);const auto& desc=texture->desc.standard;
                    if(desc.Usage!=D3D11_USAGE_DEFAULT || desc.SampleDesc.Count!=1 || (desc.BindFlags&D3D11_BIND_DEPTH_STENCIL) ||
                        command->update_offset || command->update_subresource>=UINT64(desc.MipLevels)*(texture->volume ? 1:desc.ArraySize))throw capture::Error("invalid captured texture update range");
                    UINT rows=0;UINT64 row_bytes=0;D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
                    device->d3d12->GetCopyableFootprints(&texture->layout.resource_desc,command->update_subresource,1,0,&footprint,&rows,&row_bytes,nullptr);
                    if(!row_bytes || command->update_row_pitch!=row_bytes || command->update_slice_pitch!=row_bytes*rows ||
                        data.size()!=row_bytes*rows*footprint.Footprint.Depth)throw capture::Error("invalid captured update pitches/payload");
                }
                command->update_bytes.assign(data.begin(),data.end());
            } else if(kind==RecordedCommand::copy_resource || kind==RecordedCommand::resolve) {
                auto* destination=get<GraphicsObject>(in.pod<UINT>());auto* source=get<GraphicsObject>(in.pod<UINT>());
                if(!destination || !source || (kind==RecordedCommand::resolve &&
                    (destination->vtable!=texture_vtable().data() || source->vtable!=texture_vtable().data())))throw capture::Error("invalid captured copy resources");
                command->update_resource=reinterpret_cast<IUnknown*>(destination);command->copy_source=reinterpret_cast<IUnknown*>(source);
                const auto r=in.pod<std::array<UINT,5>>();command->copy_region={r[0],r[1],r[2],r[3],r[4]};command->copy_region.box=in.pod<D3D11_BOX>();
                const auto box=in.pod<UINT>(),partial=in.pod<UINT>();if(box>1 || partial>1)throw capture::Error("invalid captured copy mode");command->copy_region.has_box=box!=0;
                command->partial_copy=partial!=0;command->count=in.pod<UINT>();
            } else {
                field(in,command->view);if(!command->view)throw capture::Error("captured operation has no view");
                const UINT type=kind==RecordedCommand::clear_color ? 0:kind==RecordedCommand::clear_depth ? 1:(kind==RecordedCommand::generate_mips || kind==RecordedCommand::min_lod) ? 2:3;
                if(command->view->view_type!=type)throw capture::Error("captured operation view type mismatch");
                command->color=in.pod<decltype(command->color)>();command->depth=in.pod<FLOAT>();command->clear_flags=in.pod<UINT>();command->stencil=in.pod<UINT8>();
                command->clear_values=in.pod<decltype(command->clear_values)>();const auto floating=in.pod<UINT>();if(floating>1)throw capture::Error("invalid captured UAV clear mode");command->uav_float=floating!=0;
                if(kind==RecordedCommand::min_lod) {
                    UINT first=0;if(!std::isfinite(command->depth) || command->depth<0 || !srv_mip_clamp(command->view->native_srv,first))throw capture::Error("invalid captured LOD operation");
                }
            }
            in.end();list->commands.push_back(std::move(command));
        }
        return list;
    }
    void verify_images() const {
        for(const auto& expected:document.images) {
            auto* texture=get<Texture>(expected.object);std::string hash;UINT64 bytes=0;
            const auto hr=snapshot_title_gpu_capture_image(texture->gpu,hash,bytes,document.schema>=5);capture_require(hr,"replay native output image");
            if(hr!=S_OK || bytes!=expected.bytes || hash!=expected.hash)throw capture::Error("replay native pixel mismatch object="+std::to_string(expected.object)+
                " bytes="+std::to_string(bytes)+" expected="+expected.hash+" actual="+hash);
        }
    }
};
struct CaptureGpuSpan {
    Device* device;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> query;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>,2> allocators;
    std::array<Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>,2> lists;
    UINT64 frequency=0,value=0;
    explicit CaptureGpuSpan(Device* d):device(d) {
        const D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,2,0};
        capture_require(d->d3d12->CreateQueryHeap(&desc,IID_PPV_ARGS(&query)),"replay timestamps");
        capture_require(d->queue->GetTimestampFrequency(&frequency),"replay GPU clock");if(!frequency)throw capture::Error("invalid GPU clock");
        D3D12_RESOURCE_DESC buffer{};buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=16;
        buffer.Height=buffer.DepthOrArraySize=buffer.MipLevels=1;buffer.SampleDesc.Count=1;buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
        capture_require(d->d3d12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)),"replay timestamp readback");
        capture_require(d->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)),"replay timestamp fence");
        for(UINT i=0;i<2;++i) {
            capture_require(d->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocators[i])),"replay timestamp allocator");
            capture_require(d->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocators[i].Get(),nullptr,IID_PPV_ARGS(&lists[i])),"replay timestamp list");
            capture_require(lists[i]->Close(),"close replay timestamp list");
        }
    }
    void prepare() {
        for(UINT i=0;i<2;++i) {
            capture_require(allocators[i]->Reset(),"reset replay timestamp allocator");capture_require(lists[i]->Reset(allocators[i].Get(),nullptr),"reset replay timestamp list");
            lists[i]->EndQuery(query.Get(),D3D12_QUERY_TYPE_TIMESTAMP,i);
            if(i)lists[i]->ResolveQueryData(query.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,2,readback.Get(),0);
            capture_require(lists[i]->Close(),"close replay timestamp list");
        }
    }
    void submit(UINT i) {ID3D12CommandList* commands[]{lists[i].Get()};device->queue->ExecuteCommandLists(1,commands);}
    double finish() {
        submit(1);capture_require(device->queue->Signal(fence.Get(),++value),"signal replay timestamp fence");
        Microsoft::WRL::Wrappers::Event event(CreateEventW(nullptr,FALSE,FALSE,nullptr));if(!event.IsValid())throw capture::Error("replay timestamp event unavailable");
        capture_require(fence->SetEventOnCompletion(value,event.Get()),"wait replay timestamp fence");
        if(WaitForSingleObject(event.Get(),5000)!=WAIT_OBJECT_0)throw capture::Error("replay timestamp timeout");
        void* mapped=nullptr;const D3D12_RANGE range{0,16};capture_require(readback->Map(0,&range,&mapped),"map replay timestamps");
        UINT64 ticks[2];std::memcpy(ticks,mapped,sizeof ticks);const D3D12_RANGE no_write{0,0};readback->Unmap(0,&no_write);
        if(ticks[1]<ticks[0])throw capture::Error("non-monotonic GPU timestamps");
        // This span includes queue idle gaps while the producer records work; it is not GPU busy time.
        return double(ticks[1]-ticks[0])*1000/double(frequency);
    }
};
struct CapturePass {double wall=0,gpu_span=0,producer=0,worker=0,wait=0,constants=0,buffers=0,reserve=0;UINT64 synchronous=0,queued=0;};
std::string capture_native_frame_image(Device* device,ID3D12Resource* source) {
    const auto desc=source->GetDesc();
    if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count!=1 || desc.MipLevels!=1 || desc.DepthOrArraySize!=1)throw capture::Error("unsupported frame output shape");
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT rows=0;UINT64 row_bytes=0,bytes=0;
    device->d3d12->GetCopyableFootprints(&desc,0,1,0,&footprint,&rows,&row_bytes,&bytes);
    if(!bytes || bytes>capture::byte_limit)throw capture::Error("frame output exceeds budget");
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=bytes;
    buffer.Height=buffer.DepthOrArraySize=buffer.MipLevels=1;buffer.SampleDesc.Count=1;buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    capture_require(device->d3d12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)),"frame output readback");
    capture_require(device->d3d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator)),"frame output allocator");
    capture_require(device->d3d12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&list)),"frame output list");
    capture_require(device->d3d12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)),"frame output fence");
    D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition={source,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE};list->ResourceBarrier(1,&barrier);
    D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=source;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;
    list->CopyTextureRegion(&to,0,0,0,&from,nullptr);std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);list->ResourceBarrier(1,&barrier);
    capture_require(list->Close(),"frame output close");ID3D12CommandList* lists[]{list.Get()};device->queue->ExecuteCommandLists(1,lists);
    capture_require(device->queue->Signal(fence.Get(),1),"frame output signal");Microsoft::WRL::Wrappers::Event event(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    if(!event.IsValid())throw capture::Error("frame output event unavailable");capture_require(fence->SetEventOnCompletion(1,event.Get()),"frame output wait");
    if(WaitForSingleObject(event.Get(),5000)!=WAIT_OBJECT_0)throw capture::Error("frame output timeout");
    void* mapped=nullptr;const D3D12_RANGE range{0,SIZE_T(bytes)};capture_require(readback->Map(0,&range,&mapped),"map frame output");
    detail::Sha256 hash;for(UINT row=0;row<rows;++row)hash.update({static_cast<const BYTE*>(mapped)+footprint.Offset+SIZE_T(row)*footprint.Footprint.RowPitch,SIZE_T(row_bytes)});
    const D3D12_RANGE no_write{0,0};readback->Unmap(0,&no_write);return hash.finish();
}
struct CapturePresentation {
    DxgiObject presentation;
    Microsoft::WRL::ComPtr<ID3D12Resource> output;
    CapturePresentation(Device* device,const CaptureFrameInfo& frame) {
        presentation.device=device;
        if(frame.format!=DXGI_FORMAT_B8G8R8A8_UNORM && frame.format!=DXGI_FORMAT_R8G8B8A8_UNORM &&
            frame.format!=DXGI_FORMAT_R10G10B10A2_UNORM && frame.format!=DXGI_FORMAT_R16G16B16A16_FLOAT)throw capture::Error("unsupported frame output format");
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=frame.width;desc.Height=frame.height;
        desc.DepthOrArraySize=desc.MipLevels=1;desc.Format=DXGI_FORMAT(frame.format);desc.SampleDesc.Count=1;
        desc.Flags=frame.display ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET:D3D12_RESOURCE_FLAG_NONE;
        capture_require(device->d3d12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&output)),"replay frame target");
        if(frame.display){presentation.display=std::make_unique<DisplayTransfer>();capture_require(presentation.display->initialize(device->d3d12,desc.Format),"replay display transfer");}
    }
    void render(Texture* source) {
        capture_require(graphics_call(presentation.device,[&]{return transfer_present_image(&presentation,source,output.Get(),false);}),"replay presentation image");
    }
};
HRESULT replay_immediate(Context* context,const RecordedCommand& command) {
    auto* indirect=reinterpret_cast<Buffer*>(command.indirect_buffer.Get());
    if(capture_draw_operation(command.kind)) {
        context->deferred_set.reset();inherit_unset_bindings(*context,*command.state);context->deferred_set=command.state->deferred_set;
        context->inline_state=command.state->inline_state;context->creation_flags=command.state->creation_flags;
        if(command.kind==RecordedCommand::dispatch)return execute_compute(context,command.count,command.first,UINT(command.base),indirect,command.indirect_offset);
        return execute_draw(context,command.count,command.first,command.base,command.kind==RecordedCommand::draw_indexed,command.instances,command.first_instance,indirect,command.indirect_offset);
    }
    if(command.kind==RecordedCommand::clear_color || command.kind==RecordedCommand::clear_depth)return clear_view(context,command.view,
        command.kind==RecordedCommand::clear_color ? command.color.data():nullptr,command.depth,command.clear_flags,command.stencil);
    if(command.kind==RecordedCommand::clear_uav)return clear_uav(context,command.view,&command.clear_values,command.uav_float);
    if(command.kind==RecordedCommand::generate_mips)return generate_mips(context,command.view);
    if(command.kind==RecordedCommand::min_lod)return set_srv_min_lod(context,command.view,command.depth);
    if(command.kind==RecordedCommand::gpu_event)return execute_gpu_event(context,command.count);
    if(command.kind==RecordedCommand::gpu_wait)return execute_gpu_wait(context);
    if(command.kind==RecordedCommand::copy_structure_count)return copy_structure_count(context,reinterpret_cast<Buffer*>(command.update_resource.Get()),command.update_offset,command.view);
    if(command.kind==RecordedCommand::update)return execute_update(command);
    if(command.kind==RecordedCommand::write_value)return execute_write_value(context,command.destination,command.count,command.destination_owner);
    if(command.kind==RecordedCommand::copy_resource)return copy_resource(context,reinterpret_cast<GraphicsObject*>(command.update_resource.Get()),reinterpret_cast<GraphicsObject*>(command.copy_source.Get()),command.partial_copy ? &command.copy_region:nullptr);
    if(command.kind==RecordedCommand::resolve)return resolve_resource(context,reinterpret_cast<Texture*>(command.update_resource.Get()),command.copy_region.destination_subresource,
        reinterpret_cast<Texture*>(command.copy_source.Get()),command.copy_region.source_subresource,DXGI_FORMAT(command.count));
    throw capture::Error("unrepresented immediate replay operation");
}
void reset_capture_counters() {
    for(auto& ticks:graphics_wait_ticks)ticks=0;
    graphics_call_ticks=0;graphics_work_ticks=0;queued_constant_ticks=0;queued_buffer_ticks=0;queued_reserve_ticks=0;graphics_guarded_sync=0;graphics_queued_calls=0;
}
}

HRESULT replay_graphics_capture(const std::wstring& path,const std::wstring& system_modules,UINT passes,bool warp,const std::wstring& report) try {
    if(passes<2 || passes>128 || report.empty())return E_INVALIDARG;
    if(std::filesystem::exists(detail::file_path(report)) || std::filesystem::exists(detail::file_path(report+L".pending")))throw capture::Error("replay report already exists");
    CaptureDocument document(path);const auto modules=std::filesystem::path(system_modules);
    if((!document.abi_hash.empty() && capture::file_digest(modules/L"combase.dll")!=document.abi_hash) || capture::file_digest(modules/L"xg_x.dll")!=document.xg_hash)throw capture::Error("capture module identity mismatch");
    capture_require(bind_d3d11x_abi((modules/L"combase.dll").wstring()),"replay graphics ABI");capture_require(bind_xg_module((modules/L"xg_x.dll").wstring()),"replay XG identity");capture_require(initialize_xg_module(),"replay XG initialization");
    SetEnvironmentVariableW(L"XONE_ERA_TIMING",L"1");set_graphics_diagnostics(false,warp);
    CaptureMemory memory(document);memory.restore();void* raw_device=nullptr;void* raw_context=nullptr;
    CreateParameters parameters{0x1000b,document.flags,nullptr,nullptr,0x3f,0,0,0,0};
    capture_require(D3D11XCreateDeviceX(&parameters,&raw_device,&raw_context),"replay ERA device");
    Microsoft::WRL::ComPtr<IUnknown> device_owner;device_owner.Attach(reinterpret_cast<IUnknown*>(raw_device));
    Microsoft::WRL::ComPtr<IUnknown> context_owner;context_owner.Attach(reinterpret_cast<IUnknown*>(raw_context));
    auto* device=static_cast<Device*>(raw_device);auto* context=static_cast<Context*>(raw_context);
    struct DrainLabels {Device* device;~DrainLabels(){graphics_call(device,[&]{(void)retire_value_writes(device);});}} drain_labels{device};
    CaptureGpuSpan gpu_span(device);
    CaptureObjects objects(device,document,memory);objects.load();
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> lists;SIZE_T command_count=0;
    const auto add_list=[&](const auto& commands,UINT flags) {
        auto list=objects.command_list(commands,flags);Microsoft::WRL::ComPtr<IUnknown> owner;owner.Attach(reinterpret_cast<IUnknown*>(list.release()));
        command_count+=commands.size();lists.push_back(std::move(owner));
    };
    if(document.whole_frame())for(const auto& packet:document.packets)add_list(packet.commands,packet.flags);
    else add_list(document.commands,0);
    std::unique_ptr<CapturePresentation> presentation;Texture* frame_source=nullptr;
    if(document.whole_frame()) {
        frame_source=objects.get<Texture>(document.frame.source);if(!frame_source || frame_source->desc.standard.Width!=document.frame.width || frame_source->desc.standard.Height!=document.frame.height)
            throw capture::Error("captured frame source shape changed");
        presentation=std::make_unique<CapturePresentation>(device,document.frame);
    }
    std::vector<CapturePass> measurements;std::string reference;const auto session_start=timing_tick();
    for(UINT pass=0;pass<passes;++pass) {
        memory.restore();graphics_call(device,[&]{for(const auto& [texture,clear]:objects.initial_clears)texture->gpu.clear=clear;
            for(const auto& [view,lod]:objects.initial_lods)capture_require(set_srv_min_lod(context,view,lod),"restore replay LOD");});
        gpu_span.prepare();reset_capture_counters();const auto started=timing_tick();gpu_span.submit(0);
        if(document.whole_frame()) {
            for(SIZE_T i=0;i<document.packets.size();++i) {
                const auto& packet=document.packets[i];
                if(!packet.reads.empty() || !packet.patches.empty())capture_require(graphics_call(device,[&]{return retire_value_writes(device);}),"retire replay label CPU dependency");
                memory.apply(packet);auto* list=reinterpret_cast<CommandList*>(lists[i].Get());
                if(packet.kind==0)context_execute_list(context,list,0);
                else if(packet.kind==1)capture_require(replay_immediate(context,*list->commands.front()),"replay immediate frame operation");
                else if(packet.kind==2)graphics_call(device,[]{});
                else presentation->render(frame_source);
            }
        } else context_execute_list(context,reinterpret_cast<CommandList*>(lists.front().Get()),0);
        graphics_call(device,[&]{finish_draw_batch(context);retire_graphics_submissions(device,true);capture_require(retire_value_writes(device),"retire replay labels");});
        CapturePass sample;sample.wall=timing_ms(timing_tick()-started);sample.producer=timing_ms(LONGLONG(graphics_call_ticks.load()));sample.worker=timing_ms(LONGLONG(graphics_work_ticks.load()));
        LONGLONG wait_ticks=0;
        for(const auto& ticks:graphics_wait_ticks)wait_ticks+=LONGLONG(ticks.load());
        sample.wait=timing_ms(wait_ticks);sample.constants=timing_ms(LONGLONG(queued_constant_ticks.load()));sample.buffers=timing_ms(LONGLONG(queued_buffer_ticks.load()));sample.reserve=timing_ms(LONGLONG(queued_reserve_ticks.load()));
        sample.synchronous=graphics_guarded_sync.load();sample.queued=graphics_queued_calls.load();
        sample.gpu_span=gpu_span.finish();
        objects.verify_images();
        if(presentation) {const auto actual=capture_native_frame_image(device,presentation->output.Get());
            if(actual!=document.frame_output_hash)throw capture::Error("replay presented image mismatch expected="+document.frame_output_hash+" actual="+actual);}
        const auto digest=memory.verify();if(pass && digest!=reference)throw capture::Error("replay is not repeatable");reference=digest;measurements.push_back(sample);
        std::fprintf(stderr,"xone-era: graphics replay pass=%u wall_ms=%.3f equivalent=1\n",pass,sample.wall);
        if(timing_ms(timing_tick()-session_start)>120000)throw capture::Error("replay duration limit reached");
    }
    const auto adapter=device->d3d12->GetAdapterLuid();
    lists.clear();graphics_call(device,[&]{clear_context_bindings(context);retire_graphics_submissions(device,true);});objects.objects.clear();forget_title_gpu_pools(device->d3d12);
    std::ostringstream output;output<<"{\"schema\":1,\"scope\":\""<<(document.whole_frame() ? "era_frame_stream":"era_command_stream")<<"\",\"equivalent\":true,\"repeatable\":true,\"capture_sha256\":\""<<capture::digest(document.storage)<<"\",\"title_sha256\":\""<<document.title_hash<<"\",\"capture_runtime_sha256\":\""<<document.capture_runtime_hash<<"\",\"output_sha256\":\""<<reference
        <<"\",\"adapter_luid\":\""<<UINT(adapter.HighPart)<<":"<<adapter.LowPart<<"\",\"commands\":"<<command_count<<",\"memory_checks\":"<<document.expected.size()<<",\"image_checks\":"<<document.images.size()<<",\"frame_count\":"<<(document.whole_frame() ? 1:0)<<",\"frame_output_sha256\":\""<<document.frame_output_hash<<"\",\"rendering_replay_fps\":";
    if(document.whole_frame() && measurements.size()>2){double wall=0;for(SIZE_T i=2;i<measurements.size();++i)wall+=measurements[i].wall;output<<1000*double(measurements.size()-2)/wall;}else output<<"null";
    output<<",\"limitation\":\"Restored renderer workload and native presentation transfer; excludes initial CPU materialization, title CPU, audio, simulation and OS pacing. GPU span includes queue idle.\",\"passes\":[";
    for(UINT i=0;i<measurements.size();++i){const auto& m=measurements[i];if(i)output<<',';output<<"{\"pass\":"<<i<<",\"wall_ms\":"<<m.wall<<",\"gpu_queue_span_ms\":"<<m.gpu_span<<",\"producer_inclusive_ms\":"<<m.producer<<",\"worker_inclusive_ms\":"<<m.worker<<",\"future_get_ms\":"<<m.wait
        <<",\"constant_capture_ms\":"<<m.constants<<",\"buffer_capture_ms\":"<<m.buffers<<",\"reservation_ms\":"<<m.reserve<<",\"sync_fallbacks\":"<<m.synchronous<<",\"queued\":"<<m.queued<<'}';}output<<"]}\n";
    const auto text=output.str();capture::publish(report,{reinterpret_cast<const std::uint8_t*>(text.data()),text.size()},false);
    std::fprintf(stderr,"xone-era: graphics replay complete equivalent=1 repeatable=1 commands=%zu passes=%u\n",command_count,passes);return S_OK;
} catch(const std::bad_alloc&){return E_OUTOFMEMORY;}catch(const std::exception& error){std::fprintf(stderr,"xone-era: graphics replay refused: %s\n",error.what());return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);}
