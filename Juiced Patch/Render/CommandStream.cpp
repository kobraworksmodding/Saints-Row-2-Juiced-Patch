// CommandStream.cpp
// --------------------
// The render thread writes ~60k commands a frame into a buffer and the d3d thread turns each one into a device call.
// About a third of those calls set something that's already set (shader constants mostly) or that gets overwritten
// before anything is drawn. Every one of them costs a lock and a state check in the driver, or in DXVK, and
// "new" constants that are the same as the old ones still make it upload them again for the next draw.
//
// This replays the same commands but remembers what the device has, so only real changes reach it, right before the draw
// that needs them. Constants the current shader doesn't read wait until there's one that does.
// What each draw sees is identical. Anything rare is handed to the game's own function, one command at a time.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <d3d9.h>
#include <emmintrin.h>
#include <intrin.h>
#include <algorithm>
#include <climits>
#include <cstring>
#include <iterator>
#include "CommandStream.h"

namespace CommandStream
{
	IDirect3DBaseTexture9* (*FixCubemapTexture)(IDirect3DBaseTexture9* texture) = nullptr;

	namespace
	{
		volatile uint32_t& ExecuteWrite = *(volatile uint32_t*)0x033D62F4;
		volatile uint32_t& ReadPos = *(volatile uint32_t*)0x033D6300;
		IDirect3DDevice9* volatile& GameDevice = *(IDirect3DDevice9* volatile*)0x0252A2D0;
		IDirect3DDevice9* const LostDevice = (IDirect3DDevice9*)0x00EC24CC; // the game's do-nothing one
		IDirect3DBaseTexture9** const VertexTextures = (IDirect3DBaseTexture9**)0x022FFCC8;
		const auto GameReplay = (void(__cdecl*)())0x00D20360;

		enum Op : uint32_t {
			OpEndScene = 1, OpPixelShader = 3, OpVertexShader = 4, OpVertexDecl = 5, OpVSConst = 6, OpPSConst = 7, OpStream = 8, OpNone = 9,
			OpIndices = 10, OpDraw = 11, OpDrawIndexed = 12, OpDrawUP = 13, OpTexture = 14, OpRenderState = 15,
			OpRenderTarget = 16, OpDepthStencil = 17, OpSampler = 19, OpPresent = 20, OpScissor = 21, OpVertexTexture = 23,
			OpViewport = 24, OpQueryBegin = 25, OpQueryEnd = 26
		};

		// -1 = the game's replayer runs freely, otherwise how many more commands it may take
		int game_replay_budget = -1;

		struct alignas(64) ReadCache {
			uint32_t last_read = 0;
			uint32_t known_end = 0;
		} read_cache;

		// which float constants a shader reads
		struct ConstantUsage {
			uint32_t bits[8];
			void Add(UINT reg) { if (reg < 256) bits[reg / 32] |= 1u << (reg % 32); }
		};
		constexpr ConstantUsage UsesEverything = { ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };

		bool ParseConstantUsage(const DWORD* code, size_t count, ConstantUsage& usage) {
			usage = {};
			if (count < 2 || (code[0] & 0xFFFF) < 0x200) // no instruction lengths before shader model 2
				return false;
			for (size_t i = 1; i < count;) {
				const DWORD token = code[i++];
				if (token == D3DSIO_END)
					return true;
				const DWORD op = token & D3DSI_OPCODE_MASK;
				if (op == D3DSIO_COMMENT) {
					i += (token & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
					continue;
				}
				const size_t end = i + ((token & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT);
				if (end > count)
					return false;
				if (op == D3DSIO_DEF || op == D3DSIO_DEFI || op == D3DSIO_DEFB || op == D3DSIO_DCL) {
					i = end; // the rest isn't registers
					continue;
				}
				// these read a whole matrix from the register they name
				const UINT rows = op == D3DSIO_M4x4 || op == D3DSIO_M3x4 ? 4 : op == D3DSIO_M4x3 || op == D3DSIO_M3x3 ? 3 : op == D3DSIO_M3x2 ? 2 : 1;
				for (; i < end; ++i) {
					const DWORD param = code[i];
					const DWORD type = ((param & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) | ((param & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
					if (type != D3DSPR_CONST && (type < D3DSPR_CONST2 || type > D3DSPR_CONST4))
						continue;
					if (type != D3DSPR_CONST || (param & D3DSHADER_ADDRESSMODE_MASK) == D3DSHADER_ADDRMODE_RELATIVE)
						return false; // indexed, could be any of them
					for (UINT row = 0; row < rows; ++row)
						usage.Add((param & D3DSP_REGNUM_MASK) + row);
				}
			}
			return false;
		}

		// what we worked out about a shader or a vertex declaration, by pointer
		template <typename Value, UINT Slots>
		class ObjectCache {
			struct Entry { void* object; Value value; };
			Entry entries[Slots];
			UINT used;
		public:
			template <typename Object, typename Load>
			Value Get(Object* object, const Value& unknown, Load&& load) {
				if (!object)
					return unknown;
				UINT slot = ((uint32_t)object >> 3) * 2654435761u >> 16 & (Slots - 1);
				for (; entries[slot].object; slot = (slot + 1) & (Slots - 1))
					if (entries[slot].object == object)
						return entries[slot].value;
				if (used >= Slots / 2)
					return unknown;
				entries[slot].value = unknown;
				load(entries[slot].value);
				entries[slot].object = object;
				object->AddRef(); // so nothing else can ever get this address
				++used;
				return entries[slot].value;
			}
		};

		ObjectCache<ConstantUsage, 8192> vertex_shaders, pixel_shaders;

		template <typename Shader>
		ConstantUsage GetConstantUsage(ObjectCache<ConstantUsage, 8192>& cache, Shader* shader) {
			return cache.Get(shader, UsesEverything, [shader](ConstantUsage& usage) {
				static DWORD code[16384];
				UINT size = 0;
				ConstantUsage parsed;
				if (SUCCEEDED(shader->GetFunction(nullptr, &size)) && size && size <= sizeof(code) &&
					SUCCEEDED(shader->GetFunction(code, &size)) && ParseConstantUsage(code, size / 4, parsed))
					usage = parsed;
			});
		}

		template <UINT Count, bool Pixel>
		struct ConstantBank {
			// clean registers this close together are cheaper to resend than to split the call
			static constexpr UINT MaxGap = 2;

			alignas(16) __m128i values[Count]; // what the game set last
			uint32_t valid[Count / 32]; // values is set and the device either has it or it's dirty
			uint32_t dirty[Count / 32]; // the device doesn't have it yet
			bool changed; // something new since the last flush
			ConstantUsage usage = UsesEverything;

			void SetUsage(const ConstantUsage& shader_usage) {
				usage = shader_usage;
				changed = true;
			}

			static void Send(IDirect3DDevice9* device, UINT reg, const void* data, UINT count) {
				if constexpr (Pixel) device->SetPixelShaderConstantF(reg, (const float*)data, count);
				else device->SetVertexShaderConstantF(reg, (const float*)data, count);
			}

			void Set(IDirect3DDevice9* device, UINT reg, UINT count, const uint32_t* data) {
				if (reg >= Count || count > Count - reg) { // not something we can track, let the device deal with it
					Flush(device, UsesEverything);
					Send(device, reg, data, count);
					for (UINT r = reg; r < Count && r - reg < count; ++r)
						valid[r / 32] &= ~(1u << (r % 32));
					return;
				}
				const __m128i* source = (const __m128i*)data;
				for (UINT r = reg, end = reg + count; r < end; ++r, ++source) {
					const __m128i value = _mm_loadu_si128(source);
					const uint32_t bit = 1u << (r % 32);
					if (_mm_movemask_epi8(_mm_cmpeq_epi32(value, values[r])) == 0xFFFF && (valid[r / 32] & bit))
						continue;
					values[r] = value;
					valid[r / 32] |= bit;
					dirty[r / 32] |= bit;
					changed = true;
				}
			}

			// for the next draw
			void Flush(IDirect3DDevice9* device) {
				if (!changed)
					return;
				changed = false;
				Flush(device, usage);
			}

			void Flush(IDirect3DDevice9* device, const ConstantUsage& needed) {
				UINT start = 0, end = 0; // [start, end) still to be sent
				for (UINT word = 0; word < Count / 32; ++word) {
					uint32_t bits = dirty[word] & needed.bits[word];
					dirty[word] &= ~bits;
					while (bits) {
						unsigned long index;
						_BitScanForward(&index, bits);
						bits &= bits - 1;
						const UINT r = word * 32 + index;
						if (end != start) {
							bool joined = r - end <= MaxGap;
							for (UINT gap = end; joined && gap < r; ++gap)
								joined = (valid[gap / 32] >> (gap % 32)) & 1;
							if (joined) {
								for (UINT gap = end; gap < r; ++gap)
									dirty[gap / 32] &= ~(1u << (gap % 32));
								end = r + 1;
								continue;
							}
							Send(device, start, &values[start], end - start);
						}
						start = r;
						end = r + 1;
					}
				}
				if (end != start)
					Send(device, start, &values[start], end - start);
			}

			void Invalidate() { memset(valid, 0, sizeof(valid)); }
			void Discard() {
				Invalidate();
				memset(dirty, 0, sizeof(dirty));
			}
		};

		// render/sampler states, only the last value set before a draw goes through and only if it's a change
		template <UINT Count>
		struct StateBank {
			DWORD wanted[Count];
			DWORD known[Count];
			bool valid[Count];
			bool queued[Count];
			uint16_t queue[Count];
			UINT queue_size;

			void Set(UINT index, DWORD value) {
				wanted[index] = value;
				if (!queued[index]) {
					if (valid[index] && known[index] == value)
						return;
					queued[index] = true;
					queue[queue_size++] = (uint16_t)index;
				}
			}

			template <typename Send>
			void Flush(Send&& send) {
				for (UINT i = 0; i < queue_size; ++i) {
					const UINT index = queue[i];
					queued[index] = false;
					if (valid[index] && known[index] == wanted[index])
						continue;
					known[index] = wanted[index];
					valid[index] = true;
					send(index, wanted[index]);
				}
				queue_size = 0;
			}

			void Invalidate() { memset(valid, 0, sizeof(valid)); }
		};

		// Most meshes share a few big vertex buffers and the game binds the buffer again at another offset for each.
		// Same thing without the bind: leave it at the start and add the vertices in between to the draw's base vertex.
		struct StreamBank {
			struct Binding {
				IDirect3DVertexBuffer9* buffer;
				UINT offset, stride;
				bool operator==(const Binding&) const = default;
			};
			static constexpr UINT Count = 16;

			Binding wanted[Count];
			Binding bound[Count];
			bool known[Count]; // false = whatever the device has, set before we were looking
			bool bound_known[Count];
			uint32_t layout; // streams the vertex declaration reads, 0 = no idea
			INT base_vertex; // to be added to the draw's
			bool changed;

			void Set(IDirect3DDevice9* device, UINT stream, IDirect3DVertexBuffer9* buffer, UINT offset, UINT stride) {
				if (stream >= Count) {
					device->SetStreamSource(stream, buffer, offset, stride);
					return;
				}
				wanted[stream] = { buffer, offset, stride };
				known[stream] = true;
				changed = true;
			}

			void SetLayout(uint32_t streams) {
				layout = streams;
				changed = true;
			}

			void Bind(IDirect3DDevice9* device, UINT vertices) {
				for (UINT i = 0; i < Count; ++i) {
					if (!known[i])
						continue;
					Binding binding = wanted[i];
					if (layout >> i & 1)
						binding.offset -= vertices * binding.stride;
					if (bound_known[i] && bound[i] == binding)
						continue;
					bound[i] = binding;
					bound_known[i] = true;
					device->SetStreamSource(i, binding.buffer, binding.offset, binding.stride);
				}
				base_vertex = (INT)vertices;
			}

			void Flush(IDirect3DDevice9* device) {
				if (!changed)
					return;
				changed = false;
				UINT vertices = UINT_MAX;
				for (uint32_t streams = layout; streams;) {
					unsigned long i;
					_BitScanForward(&i, streams);
					streams &= streams - 1;
					if (!known[i] || !wanted[i].buffer)
						vertices = 0;
					else if (wanted[i].stride) // 0 = the same vertex over and over
						vertices = std::min(vertices, wanted[i].offset / wanted[i].stride);
				}
				Bind(device, vertices == UINT_MAX ? 0 : vertices);
			}

			// exactly as the game wants it
			void FlushPlain(IDirect3DDevice9* device) {
				if (changed || base_vertex)
					Bind(device, 0);
				changed = true;
			}

			// DrawPrimitiveUP leaves nothing there
			void ClearFirst() {
				wanted[0] = bound[0] = {};
				known[0] = bound_known[0] = false;
				changed = true;
			}

			void Forget() {
				memset(known, 0, sizeof(known));
				memset(bound_known, 0, sizeof(bound_known));
				base_vertex = 0;
				changed = true;
			}
		};

		ObjectCache<uint32_t, 1024> vertex_layouts;

		uint32_t GetLayoutStreams(IDirect3DVertexDeclaration9* declaration) {
			return vertex_layouts.Get(declaration, 0u, [declaration](uint32_t& streams) {
				D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH + 1];
				UINT count = 0;
				if (FAILED(declaration->GetDeclaration(nullptr, &count)) || count > std::size(elements) ||
					FAILED(declaration->GetDeclaration(elements, &count)))
					return;
				for (UINT i = 0; i < count && elements[i].Stream < StreamBank::Count; ++i)
					streams |= 1u << elements[i].Stream;
			});
		}

		constexpr UINT SamplerSlots = 20; // 16 pixel + 4 vertex
		constexpr UINT SamplerTypes = 16; // D3DSAMP_ 1 to 13

		ConstantBank<256, false> vs_constants;
		ConstantBank<224, true> ps_constants;
		StreamBank streams;
		StateBank<256> render_states;
		StateBank<SamplerSlots * SamplerTypes> sampler_states;
		RECT scissor;
		bool scissor_valid;
		IDirect3DDevice9* last_device;

		void Flush(IDirect3DDevice9* device) {
			vs_constants.Flush(device);
			ps_constants.Flush(device);
			if (render_states.queue_size)
				render_states.Flush([device](UINT state, DWORD value) { device->SetRenderState((D3DRENDERSTATETYPE)state, value); });
			if (sampler_states.queue_size)
				sampler_states.Flush([device](UINT index, DWORD value) {
					const UINT slot = index / SamplerTypes;
					device->SetSamplerState(slot < 16 ? slot : slot - 16 + D3DVERTEXTEXTURESAMPLER0, (D3DSAMPLERSTATETYPE)(index % SamplerTypes), value);
				});
		}

		// also the constants no draw has needed so far
		void FlushAll(IDirect3DDevice9* device) {
			Flush(device);
			streams.FlushPlain(device);
			vs_constants.Flush(device, UsesEverything);
			ps_constants.Flush(device, UsesEverything);
		}

		// everything must be flushed before
		void Invalidate() {
			vs_constants.Invalidate();
			ps_constants.Invalidate();
			render_states.Invalidate();
			sampler_states.Invalidate();
			streams.Forget();
			scissor_valid = false;
			// until the next one is set
			vs_constants.SetUsage(UsesEverything);
			ps_constants.SetUsage(UsesEverything);
			streams.SetLayout(0);
		}

		void SetRenderState(IDirect3DDevice9* device, DWORD state, DWORD value) {
			// drivers and DXVK take these as commands (RESZ, alpha to coverage...), they have to stay in order
			if (state >= 256 || state == D3DRS_POINTSIZE || state == D3DRS_ADAPTIVETESS_X || state == D3DRS_ADAPTIVETESS_Y) {
				Flush(device);
				device->SetRenderState((D3DRENDERSTATETYPE)state, value);
				return;
			}
			render_states.Set(state, value);
		}

		void SetSamplerState(IDirect3DDevice9* device, DWORD sampler, DWORD type, DWORD value) {
			UINT slot = sampler;
			if (sampler >= D3DVERTEXTEXTURESAMPLER0 && sampler <= D3DVERTEXTEXTURESAMPLER3)
				slot = sampler - D3DVERTEXTEXTURESAMPLER0 + 16;
			else if (sampler >= 16)
				slot = SamplerSlots;
			if (slot >= SamplerSlots || type >= SamplerTypes) {
				Flush(device);
				device->SetSamplerState(sampler, (D3DSAMPLERSTATETYPE)type, value);
				return;
			}
			sampler_states.Set(slot * SamplerTypes + type, value);
		}

		// same as the game's 0xCF5900
		UINT VertexCount(DWORD type, UINT primitives) {
			switch (type) {
			case D3DPT_POINTLIST: return primitives;
			case D3DPT_LINELIST: return primitives * 2;
			case D3DPT_LINESTRIP:
			case D3DPT_TRIANGLEFAN: // sic, it's how many vertices the game puts in the stream
				return primitives + 1;
			case D3DPT_TRIANGLELIST: return primitives * 3;
			case D3DPT_TRIANGLESTRIP: return primitives + 2;
			default: return (UINT)-1;
			}
		}

		// true if there's something past read. The render thread moves everything back to the start once we've read it all
		bool Refresh(uint32_t& read, uint32_t& end) {
			do {
				read = ReadPos;
				end = ExecuteWrite;
			} while (read != ReadPos); // it did so between the two
			return read < end;
		}
	}

	// the d3d thread checks the render thread's write position before every render command (~85k a frame),
	// that sits in the cache line the render thread writes for every command it adds so each check missed,
	// remember the end we last saw and only look again once we catch up to it (Clippy95)
	bool __cdecl HasData() {
		if (game_replay_budget == 0)
			return false;
		if (game_replay_budget > 0)
			--game_replay_budget;
		const uint32_t read = ReadPos;
		if (read < read_cache.last_read) // flushed, everything went back to the start
			read_cache.known_end = 0;
		read_cache.last_read = read;
		if (read < read_cache.known_end)
			return true;
		read_cache.known_end = ExecuteWrite;
		return read < read_cache.known_end;
	}

	void __cdecl Replay() {
		uint32_t read, end;
		if (!Refresh(read, end))
			return;

		IDirect3DDevice9* device = GameDevice;
		if (device != last_device) { // the game swaps in a dummy device while the real one is lost
			last_device = device;
			Invalidate();
			// reset under us, whatever we still had for it would be gone too
			vs_constants.Discard();
			ps_constants.Discard();
		}

		for (;;) {
			if (read >= end) {
				streams.Flush(device); // the device has to hold these before the render thread may release them
				ReadPos = read;
				if (!Refresh(read, end))
					break;
			}

			const uint32_t op = *(const uint32_t*)read;
			const uint32_t* data = (const uint32_t*)(read + 4);
			switch (op) {
			case OpVSConst:
				vs_constants.Set(device, data[0], data[1], data + 2);
				read += 12 + data[1] * 16;
				break;
			case OpPSConst:
				ps_constants.Set(device, data[0], data[1], data + 2);
				read += 12 + data[1] * 16;
				break;
			case OpSampler:
				SetSamplerState(device, data[0], data[1], data[2]);
				read += 16;
				break;
			case OpRenderState:
				SetRenderState(device, data[0], data[1]);
				read += 12;
				break;
			case OpTexture: {
				auto* texture = (IDirect3DBaseTexture9*)data[1];
				if (data[0] == 4 && texture && FixCubemapTexture)
					texture = FixCubemapTexture(texture);
				device->SetTexture(data[0], texture);
				read += 12;
				break;
			}
			case OpStream:
				streams.Set(device, data[0], (IDirect3DVertexBuffer9*)data[1], data[2], data[3]);
				read += 20;
				break;
			case OpIndices:
				device->SetIndices((IDirect3DIndexBuffer9*)data[0]);
				read += 8;
				break;
			case OpPixelShader:
				device->SetPixelShader((IDirect3DPixelShader9*)data[0]);
				ps_constants.SetUsage(device == LostDevice ? UsesEverything : GetConstantUsage(pixel_shaders, (IDirect3DPixelShader9*)data[0]));
				read += 8;
				break;
			case OpVertexShader:
				device->SetVertexShader((IDirect3DVertexShader9*)data[0]);
				vs_constants.SetUsage(device == LostDevice ? UsesEverything : GetConstantUsage(vertex_shaders, (IDirect3DVertexShader9*)data[0]));
				read += 8;
				break;
			case OpVertexDecl:
				device->SetVertexDeclaration((IDirect3DVertexDeclaration9*)data[0]);
				streams.SetLayout(device == LostDevice ? 0 : GetLayoutStreams((IDirect3DVertexDeclaration9*)data[0]));
				read += 8;
				break;
			case OpDrawIndexed:
				Flush(device);
				streams.Flush(device);
				device->DrawIndexedPrimitive((D3DPRIMITIVETYPE)data[0], (INT)data[1] + streams.base_vertex, data[2], data[3], data[4], data[5]);
				read += 28;
				break;
			case OpDraw:
				Flush(device);
				streams.Flush(device);
				device->DrawPrimitive((D3DPRIMITIVETYPE)data[0], data[1] + streams.base_vertex, data[2]);
				read += 16;
				break;
			case OpDrawUP:
				Flush(device);
				streams.FlushPlain(device);
				device->DrawPrimitiveUP((D3DPRIMITIVETYPE)data[0], data[1], data + 3, data[2]);
				streams.ClearFirst();
				read += 16 + VertexCount(data[0], data[1]) * data[2];
				break;
			case OpScissor:
				SetRenderState(device, D3DRS_SCISSORTESTENABLE, TRUE);
				if (!scissor_valid || memcmp(&scissor, data, sizeof(scissor)) != 0) {
					memcpy(&scissor, data, sizeof(scissor));
					scissor_valid = true;
					device->SetScissorRect(&scissor);
				}
				read += 20;
				break;
			case OpRenderTarget:
				device->SetRenderTarget(data[0], (IDirect3DSurface9*)data[1]);
				scissor_valid = false; // becomes the whole target
				read += 12;
				break;
			case OpDepthStencil:
				device->SetDepthStencilSurface((IDirect3DSurface9*)data[0]);
				read += 8;
				break;
			case OpViewport:
				device->SetViewport((const D3DVIEWPORT9*)data);
				read += 28;
				break;
			case OpVertexTexture:
				device->SetTexture(data[0] + D3DVERTEXTEXTURESAMPLER0, VertexTextures[data[1]]);
				read += 12;
				break;
			case OpQueryBegin:
				((IDirect3DQuery9*)data[0])->Issue(D3DISSUE_BEGIN);
				read += 8;
				break;
			case OpQueryEnd:
				((IDirect3DQuery9*)data[0])->Issue(D3DISSUE_END);
				read += 8;
				break;
			case OpNone:
				read += 12;
				break;
			default: {
				// begin/end scene, present, clear, copies, uploads: the game's own code, for this command only
				if (op == OpEndScene || op == OpPresent)
					FlushAll(device);
				else
					Flush(device);
				ReadPos = read;
				const int outer_budget = game_replay_budget;
				game_replay_budget = 1;
				GameReplay();
				game_replay_budget = outer_budget;
				device = GameDevice;
				if (op == OpEndScene || op == OpPresent || device != last_device) // draws text / may reset the device
					Invalidate();
				last_device = device;
				if (!Refresh(read, end))
					return;
				break;
			}
			}
		}
		Flush(device);
	}
}
