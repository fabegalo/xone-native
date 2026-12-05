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
struct CaptureConfig {std::wstring path;UINT frame_draws=4000,commands=16;bool armed=false;UINT observations=0;std::string title_hash,abi_hash,runtime_hash;};
std::mutex capture_configuration_mutex;
std::unique_ptr<CaptureConfig> capture_configuration;
thread_local bool inside_graphics_capture=false;
void capture_require(HRESULT result,const char* what) {if(FAILED(result))throw capture::Error(std::string(what)+" HRESULT="+std::to_string(UINT(result)));}
template<class T> CaptureBytes capture_pod_bytes(const T& value) {capture::Writer out;out.pod(value);return std::move(out.bytes);}
bool capture_draw_operation(UINT kind) {return kind==RecordedCommand::draw || kind==RecordedCommand::draw_indexed || kind==RecordedCommand::dispatch;}
bool capture_supported_operation(UINT kind) {
    return capture_draw_operation(kind) || kind==RecordedCommand::clear_color || kind==RecordedCommand::clear_depth ||
        kind==RecordedCommand::clear_uav || kind==RecordedCommand::copy_resource || kind==RecordedCommand::resolve;
}

struct CaptureBuilder {
    Device* device;
    std::unordered_map<GraphicsObject*,UINT> ids;
    std::vector<CaptureBytes> objects;
    std::map<UINT64,CaptureRegion> regions;
    std::map<std::pair<UINT64,UINT64>,CaptureMapping> mappings;
    struct Used {GraphicsObject* object;bool write;UINT first;};
    std::vector<Used> used;
    std::vector<CapturePatch> initial,expected;
    std::vector<CaptureImage> images;
    SIZE_T captured_bytes=0,metadata_bytes=0;
    explicit CaptureBuilder(Device* value):device(value) {}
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
            if(view->counter_buffer)throw capture::Error("capture requires an explicit counter view binding");
            out.pod(CaptureObject::view);out.pod(view->view_type);out.pod(object(view->resource));
            switch(view->view_type) {
            case 0:out.pod(view->rtv_desc);break;case 1:out.pod(view->dsv_desc);break;case 2:out.pod(view->srv_desc);break;case 3:out.pod(view->desc);break;
            default:throw capture::Error("unsupported captured view");
            }
            if(view->view_type==2)out.pod(view->native_srv);
            else use(view->resource,true);
        } else throw capture::Error("unsupported capture object");
        // Dependencies were inserted first, so every file reference points backwards.
        account(out.bytes.size()+8);const auto id=UINT(objects.size()+1);ids.emplace(value,id);objects.push_back(std::move(out.bytes));return id;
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
    CaptureBytes file(UINT flags,const std::vector<CaptureBytes>& commands,const CaptureConfig& provenance) {
        capture::Writer out;out.string("era_command_stream");out.pod(UINT(5));out.pod(flags);
        out.string(provenance.title_hash);out.string(provenance.abi_hash);out.string(xg_identity);out.string(provenance.runtime_hash);
        out.pod(UINT(regions.size()));for(const auto& [key,region]:regions)out.pod(region);
        out.pod(UINT(mappings.size()));for(const auto& [key,mapping]:mappings)out.pod(mapping);
        patches(out,initial);out.pod(UINT(objects.size()));for(const auto& object:objects)out.blob(object);
        out.pod(UINT(commands.size()));for(const auto& command:commands)out.blob(command);patches(out,expected);
        out.pod(UINT(images.size()));for(const auto& image:images){out.pod(image.object);out.pod(image.bytes);out.string(image.hash);}return std::move(out.bytes);
    }
};

void capture_frame_marker(Device*,UINT64 draws) {
    std::lock_guard lock(capture_configuration_mutex);
    if(capture_configuration && draws>=capture_configuration->frame_draws)capture_configuration->armed=true;
}
HRESULT capture_command_list(Context* self,CommandList* list,const std::shared_ptr<Context>& inherited,const std::shared_ptr<CurrentVersions>& versions) {
    if(inside_graphics_capture || !self->device->legacy)return S_FALSE;
    std::unique_lock configuration(capture_configuration_mutex);
    if(!capture_configuration || !capture_configuration->armed || list->commands.size()<capture_configuration->commands)return S_FALSE;
    for(const auto& command:list->commands)if(!capture_supported_operation(command->kind))return S_FALSE;
    const auto provenance=*capture_configuration;const auto path=provenance.path;configuration.unlock();
    return graphics_call(self->device,[&]() -> HRESULT {
        struct Inside {Inside(){inside_graphics_capture=true;}~Inside(){inside_graphics_capture=false;}} inside;
        bool executed=false;HRESULT execution_result=E_FAIL;
        try {
            finish_draw_batch(self);retire_graphics_submissions(self->device,true);
            CaptureBuilder builder(self->device);std::vector<CaptureBytes> commands;
            const auto version=[&](Buffer*& slot) {const auto found=versions->find(slot);if(found==versions->end())return;auto* next=reinterpret_cast<Buffer*>(found->second.Get());
                if(next==slot)return;if(next)add_ref(next);if(slot)buffer_release(slot);slot=next;};
            std::vector<std::unique_ptr<Context>> owners;
            for(const auto& original:list->commands) {
                capture::Writer command;command.pod(UINT(original->kind));
                if(!capture_draw_operation(original->kind)) {
                    if(original->kind==RecordedCommand::copy_resource || original->kind==RecordedCommand::resolve) {
                        auto* destination=reinterpret_cast<GraphicsObject*>(original->update_resource.Get());
                        command.pod(builder.object(destination));command.pod(builder.object(reinterpret_cast<GraphicsObject*>(original->copy_source.Get())));
                        const auto& r=original->copy_region;
                        command.pod(std::array<UINT,5>{r.destination_subresource,r.x,r.y,r.z,r.source_subresource});command.pod(r.box);
                        command.pod(UINT(r.has_box));command.pod(UINT(original->partial_copy));command.pod(original->count);builder.use(destination,true);
                    } else {
                        command.pod(builder.object(original->view));command.pod(original->color);command.pod(original->depth);
                        command.pod(original->clear_flags);command.pod(original->stencil);command.pod(original->clear_values);command.pod(UINT(original->uav_float));
                    }
                    builder.account(command.bytes.size()+8);commands.push_back(std::move(command.bytes));continue;
                }
                auto state=capture_draw_state(original->state.get());resolve_command_bindings(*state,*inherited);
                for(auto& stage:state->constants)for(auto& slot:stage)version(slot);for(auto& slot:state->vertex_buffers)version(slot);version(state->index_buffer);
                if(original->kind==RecordedCommand::dispatch)capture_require(refresh_compute_shader(state.get()),"capture compute state");
                else capture_require(refresh_graphics_bindings(state.get()),"capture draw state");
                command.pod(original->count);command.pod(original->first);command.pod(original->base);
                command.pod(original->instances);command.pod(original->first_instance);command.pod(builder.object(reinterpret_cast<GraphicsObject*>(original->indirect_buffer.Get())));command.pod(original->indirect_offset);
                command.blob(builder.state(*state));builder.account(command.bytes.size()+8);commands.push_back(std::move(command.bytes));owners.push_back(std::move(state));
            }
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

HRESULT configure_graphics_capture(const std::wstring& path,UINT minimum_frame_draws,UINT minimum_commands,const std::string& title_sha256,const std::wstring& original_combase) try {
    if(path.empty() || !minimum_commands || minimum_commands>capture::record_limit)return E_INVALIDARG;
    const auto file=detail::file_path(path);
    if(std::filesystem::exists(file) || std::filesystem::exists(std::filesystem::path(file.wstring()+L".pending")))return HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
    if(!std::filesystem::is_directory(file.parent_path()))return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    std::lock_guard lock(capture_configuration_mutex);
    if(capture_configuration)return HRESULT_FROM_WIN32(ERROR_BUSY);
    std::array<wchar_t,32768> executable{};const auto count=GetModuleFileNameW(nullptr,executable.data(),DWORD(executable.size()));if(!count || count>=executable.size())return E_FAIL;
    auto pending=std::make_unique<CaptureConfig>();auto& config=*pending;
    config.path=file.wstring();config.frame_draws=minimum_frame_draws;config.commands=minimum_commands;config.armed=minimum_frame_draws==0;
    config.title_hash=title_sha256;config.abi_hash=original_combase.empty() ? std::string{}:capture::file_digest(original_combase);config.runtime_hash=capture::file_digest(executable.data());
    capture_configuration=std::move(pending);graphics_capture_draws=0;graphics_capture_requested=true;return S_OK;
} catch(...){return E_FAIL;}

namespace {
struct CaptureDocument {
    CaptureBytes storage;
    UINT schema=0,flags=0;
    std::string title_hash,abi_hash,xg_hash,capture_runtime_hash;
    std::vector<CaptureRegion> regions;
    std::vector<CaptureMapping> mappings;
    struct Patch {UINT64 region,offset;std::span<const std::uint8_t> bytes;};
    std::vector<Patch> initial,expected;
    std::vector<CaptureImage> images;
    std::vector<std::span<const std::uint8_t>> objects,commands;
    const CaptureRegion& region(UINT64 address) const {
        for(const auto& r:regions)if(r.address==address)return r;
        throw capture::Error("capture references an unknown region");
    }
    void address(UINT64 pointer,UINT64 bytes) const {
        for(const auto& r:regions)if(pointer>=r.address && pointer-r.address<r.size && bytes<=r.size-(pointer-r.address))return;
        throw capture::Error("capture pointer escapes its owned regions");
    }
    explicit CaptureDocument(const std::wstring& path):storage(capture::load(path)) {
        capture::Reader in{storage};if(in.string(64)!="era_command_stream")throw capture::Error("unsupported capture scope");
        schema=in.pod<UINT>();if(schema!=4 && schema!=5)throw capture::Error("unsupported capture schema");
        flags=in.pod<UINT>();if(flags!=0x04000000)throw capture::Error("unsupported captured device profile");
        title_hash=in.string(64);abi_hash=in.string(64);xg_hash=in.string(64);capture_runtime_hash=in.string(64);
        for(const auto* hash:{&title_hash,&abi_hash,&xg_hash,&capture_runtime_hash})if(!hash->empty() && (hash->size()!=64 || hash->find_first_not_of("0123456789abcdef")!=std::string::npos))throw capture::Error("invalid capture provenance hash");
        const auto count=[&] {const auto n=in.pod<UINT>();if(n>capture::record_limit)throw capture::Error("capture record count exceeds limit");return n;};
        for(UINT n=count();n--;) {
            const auto r=in.pod<CaptureRegion>();
            if(r.address<65536 || r.address%65536 || !r.size || r.size%65536 || r.address>=(UINT64{1}<<40) || r.size>(UINT64{1}<<40)-r.address || r.flags>7)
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
        for(UINT n=count();n--;)commands.push_back(in.blob());
        patches(expected);
        for(UINT n=count();n--;) {
            CaptureImage image{in.pod<UINT>(),in.pod<UINT64>(),in.string(64)};
            if(!image.object || image.object>objects.size() || !image.bytes || image.bytes>capture::byte_limit || image.hash.size()!=64 || image.hash.find_first_not_of("0123456789abcdef")!=std::string::npos)throw capture::Error("invalid captured image check");
            images.push_back(std::move(image));
        }in.end();
        if(objects.empty() || commands.empty() || expected.empty())throw capture::Error("capture has no verifiable graphics workload");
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
                switch(type) {
                case 0:{auto desc=in.pod<D3D11_RENDER_TARGET_VIEW_DESC>();hr=device_create_rtv(device,resource,&desc,&raw);break;}
                case 1:{auto desc=in.pod<D3D11_DEPTH_STENCIL_VIEW_DESC>();hr=device_create_dsv(device,resource,&desc,&raw);break;}
                case 2:{auto desc=in.pod<D3D11_SHADER_RESOURCE_VIEW_DESC>();hr=create_srv(device,resource,&desc,&raw);auto native=in.pod<D3D12_SHADER_RESOURCE_VIEW_DESC>();
                    if(SUCCEEDED(hr) && resource->vtable==texture_vtable().data()) {
                        auto* view=static_cast<BufferView*>(raw);UINT first=0;auto* requested=srv_mip_clamp(native,first);auto* clamp=srv_mip_clamp(view->native_srv,first);
                        if(requested && clamp){if(!std::isfinite(*requested) || *requested<0)throw capture::Error("invalid captured LOD");*clamp=*requested;
                            device->d3d12->CreateShaderResourceView(static_cast<Texture*>(resource)->gpu.resource,&view->native_srv,view->host);view->applied_min_lod=*clamp;}
                    }break;}
                case 3:{auto desc=in.pod<D3D11_UNORDERED_ACCESS_VIEW_DESC>();hr=device_create_uav(device,resource,&desc,&raw);break;}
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
    std::unique_ptr<CommandList> command_list() {
        auto list=std::make_unique<CommandList>();list->device=device;list->vtable=command_list_vtable().data();list->flags=1;list->refcount=0;retain_device(device);
        for(auto bytes:document.commands) {
            capture::Reader in{bytes};auto command=std::make_shared<RecordedCommand>();const auto kind=in.pod<UINT>();
            if(!capture_supported_operation(kind) || (document.schema==4 && !capture_draw_operation(kind)))throw capture::Error("unsupported captured operation");
            command->kind=RecordedCommand::Kind(kind);
            if(capture_draw_operation(kind)) {
                command->count=in.pod<UINT>();command->first=in.pod<UINT>();command->base=in.pod<INT>();command->instances=in.pod<UINT>();command->first_instance=in.pod<UINT>();
                command->indirect_buffer=reinterpret_cast<IUnknown*>(get<Buffer>(in.pod<UINT>()));command->indirect_offset=in.pod<UINT>();command->state=state(in.blob(1u<<20));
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
                const UINT type=kind==RecordedCommand::clear_color ? 0:kind==RecordedCommand::clear_depth ? 1:3;
                if(command->view->view_type!=type)throw capture::Error("captured operation view type mismatch");
                command->color=in.pod<decltype(command->color)>();command->depth=in.pod<FLOAT>();command->clear_flags=in.pod<UINT>();command->stencil=in.pod<UINT8>();
                command->clear_values=in.pod<decltype(command->clear_values)>();const auto floating=in.pod<UINT>();if(floating>1)throw capture::Error("invalid captured UAV clear mode");command->uav_float=floating!=0;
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
void reset_capture_counters() {
    graphics_call_ticks=0;graphics_work_ticks=0;graphics_wait_ticks=0;queued_constant_ticks=0;queued_buffer_ticks=0;queued_reserve_ticks=0;graphics_guarded_sync=0;graphics_queued_calls=0;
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
    CaptureGpuSpan gpu_span(device);
    CaptureObjects objects(device,document,memory);objects.load();auto owned_list=objects.command_list();
    Microsoft::WRL::ComPtr<IUnknown> list_owner;list_owner.Attach(reinterpret_cast<IUnknown*>(owned_list.release()));auto* list=reinterpret_cast<CommandList*>(list_owner.Get());
    std::vector<CapturePass> measurements;std::string reference;const auto session_start=timing_tick();
    for(UINT pass=0;pass<passes;++pass) {
        memory.restore();gpu_span.prepare();reset_capture_counters();const auto started=timing_tick();gpu_span.submit(0);
        context_execute_list(context,list,0);
        graphics_call(device,[&]{finish_draw_batch(context);retire_graphics_submissions(device,true);});
        CapturePass sample;sample.wall=timing_ms(timing_tick()-started);sample.producer=timing_ms(LONGLONG(graphics_call_ticks.load()));sample.worker=timing_ms(LONGLONG(graphics_work_ticks.load()));
        sample.wait=timing_ms(LONGLONG(graphics_wait_ticks.load()));sample.constants=timing_ms(LONGLONG(queued_constant_ticks.load()));sample.buffers=timing_ms(LONGLONG(queued_buffer_ticks.load()));sample.reserve=timing_ms(LONGLONG(queued_reserve_ticks.load()));
        sample.synchronous=graphics_guarded_sync.load();sample.queued=graphics_queued_calls.load();
        sample.gpu_span=gpu_span.finish();
        objects.verify_images();const auto digest=memory.verify();if(pass && digest!=reference)throw capture::Error("replay is not repeatable");reference=digest;measurements.push_back(sample);
        std::fprintf(stderr,"xone-era: graphics replay pass=%u wall_ms=%.3f equivalent=1\n",pass,sample.wall);
        if(timing_ms(timing_tick()-session_start)>120000)throw capture::Error("replay duration limit reached");
    }
    const auto adapter=device->d3d12->GetAdapterLuid();
    list_owner.Reset();graphics_call(device,[&]{clear_context_bindings(context);retire_graphics_submissions(device,true);});objects.objects.clear();forget_title_gpu_pools(device->d3d12);
    std::ostringstream output;output<<"{\"schema\":1,\"scope\":\"era_command_stream\",\"equivalent\":true,\"repeatable\":true,\"capture_sha256\":\""<<capture::digest(document.storage)<<"\",\"title_sha256\":\""<<document.title_hash<<"\",\"capture_runtime_sha256\":\""<<document.capture_runtime_hash<<"\",\"output_sha256\":\""<<reference
        <<"\",\"adapter_luid\":\""<<UINT(adapter.HighPart)<<":"<<adapter.LowPart<<"\",\"commands\":"<<document.commands.size()<<",\"memory_checks\":"<<document.expected.size()<<",\"image_checks\":"<<document.images.size()<<",\"passes\":[";
    for(UINT i=0;i<measurements.size();++i){const auto& m=measurements[i];if(i)output<<',';output<<"{\"pass\":"<<i<<",\"wall_ms\":"<<m.wall<<",\"gpu_queue_span_ms\":"<<m.gpu_span<<",\"producer_inclusive_ms\":"<<m.producer<<",\"worker_inclusive_ms\":"<<m.worker<<",\"future_get_ms\":"<<m.wait
        <<",\"constant_capture_ms\":"<<m.constants<<",\"buffer_capture_ms\":"<<m.buffers<<",\"reservation_ms\":"<<m.reserve<<",\"sync_fallbacks\":"<<m.synchronous<<",\"queued\":"<<m.queued<<'}';}output<<"]}\n";
    const auto text=output.str();capture::publish(report,{reinterpret_cast<const std::uint8_t*>(text.data()),text.size()},false);
    std::fprintf(stderr,"xone-era: graphics replay complete equivalent=1 repeatable=1 commands=%zu passes=%u\n",document.commands.size(),passes);return S_OK;
} catch(const std::bad_alloc&){return E_OUTOFMEMORY;}catch(const std::exception& error){std::fprintf(stderr,"xone-era: graphics replay refused: %s\n",error.what());return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);}
