/**
 * @file      GltfLoader.cpp
 * @author    Lubomír Tomandl (info@web-data.cz)
 * @brief     Načtení souborů glTF/GLB pomocí knihovny cgltf do paměťového modelu (viz GltfScene.h)
 * @version   1.0
 *
 * @copyright (c) Lubomír Tomandl - Angry Developer Studio
 *
 * Akcesory čte cgltf (cgltf_accessor_unpack_floats) včetně kvantizovaných a normalizovaných hodnot (KHR_mesh_quantization)
 * a řídkých akcesorů. Soubory načítá tento modul sám (cesty Unicode). Soubor glTF smí odkazovat na další soubory jen
 * relativními cestami uvnitř svého adresáře, ne na absolutní cesty ani na ".." (přečtený obsah by se jinak mohl dostat
 * do výstupních souborů textur).
 */

// Hlavičkové soubory C++
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>

// Hlavičkové soubory knihovny cgltf
#include <cgltf/cgltf.h>

// Hlavičkové soubory projektu
#include "GltfLoader.h"
#include "Log.h"
#include "TextUtil.h"

namespace Gltf {

	namespace fs = std::filesystem;

	namespace {

		/// Nejvyšší počet prvků jednoho akcesoru (chrání před paměťovou bombou v poškozených souborech)
		constexpr size_t MAX_ACCESSOR_COUNT = size_t(1) << 27;

		/// Odmítne akcesor s více prvky, než je MAX_ACCESSOR_COUNT
		void CheckAccessorSize(const cgltf_accessor &accessor, const char *what)
		{
			if (accessor.count > MAX_ACCESSOR_COUNT) {
				throw std::runtime_error(std::string(what) + ": the accessor has too many elements (" + std::to_string(accessor.count) + ")");
			}
		}

		/// Řetězec z cgltf (může být nullptr)
		std::string Str(const char *text)
		{
			return text ? std::string(text) : std::string();
		}

		/// Popis výsledku funkce cgltf pro chybová hlášení
		const char *ResultText(cgltf_result result)
		{
			switch (result) {
				case cgltf_result_data_too_short:
					return "the data are shorter than they should be";
				case cgltf_result_unknown_format:
					return "unknown or unsupported format";
				case cgltf_result_invalid_json:
					return "invalid JSON";
				case cgltf_result_invalid_gltf:
					return "invalid glTF structure";
				case cgltf_result_file_not_found:
					return "a referenced file was not found";
				case cgltf_result_io_error:
					return "read error";
				case cgltf_result_out_of_memory:
					return "out of memory";
				case cgltf_result_legacy_gltf:
					return "glTF 1.0 is not supported";
				default:
					return "unknown error";
			}
		}

		/// Přečte celý soubor
		std::vector<uint8_t> ReadWholeFile(const fs::path &path, const std::string &label)
		{
			std::ifstream file(path, std::ios::binary | std::ios::ate);

			if (!file) {
				throw std::runtime_error("Unable to open " + label);
			}

			const std::streamoff size = file.tellg();

			if (size < 0) {
				throw std::runtime_error("Unable to read " + label);
			}

			std::vector<uint8_t> data(static_cast<size_t>(size));
			file.seekg(0);

			if (!data.empty() && !file.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(data.size()))) {
				throw std::runtime_error("Unable to read " + label);
			}

			return data;
		}

		/// Cesta k souboru, na který odkazuje URI (už bez kódování procent); absolutní cesty a cesty s ".." odmítne
		fs::path ResolveReference(const fs::path &directory, const std::string &decodedUri)
		{
			const fs::path relative = TextUtil::PathFromUtf8(decodedUri);

			if (relative.empty() || relative.is_absolute() || relative.has_root_name() || relative.has_root_directory()) {
				throw std::runtime_error("The file refers to the file '" + decodedUri + "' by an absolute or empty path, which is not allowed");
			}

			for (const fs::path &part : relative) {

				if (part == "..") {
					throw std::runtime_error("The file refers to '" + decodedUri + "' outside of its own directory, which is not allowed");
				}
			}

			return directory / relative;
		}

		/// Kontext čtení externích vyrovnávacích pamětí přes cgltf (FileOptions::user_data)
		struct FileContext {
			fs::path directory; // adresář dokumentu glTF
			std::string error;	// důvod poslední chyby čtení (cgltf vrací jen kód)
		};

		/// Čtení souboru pro cgltf_load_buffers: cesta je URI bez kódování procent (viz Load); soubor musí mít aspoň *size bajtů
		cgltf_result ReadFileCallback(const cgltf_memory_options *, const cgltf_file_options *options, const char *path, cgltf_size *size, void **data)
		{
			auto &context = *static_cast<FileContext *>(options->user_data);

			try {
				const std::vector<uint8_t> content = ReadWholeFile(ResolveReference(context.directory, path), std::string("the referenced file: ") + path);

				if (*size > content.size()) {
					throw std::runtime_error(std::string("The referenced file '") + path + "' is shorter than the buffer it contains");
				}

				const size_t length = *size ? static_cast<size_t>(*size) : content.size();
				void *copy = std::malloc(length ? length : 1);

				if (!copy) {
					return cgltf_result_out_of_memory;
				}

				std::memcpy(copy, content.data(), length);
				*size = length;
				*data = copy;

				return cgltf_result_success;
			}
			catch (const std::exception &ex) {
				context.error = ex.what();

				return cgltf_result_io_error;
			}
		}

		/// Uvolnění dat přečtených přes ReadFileCallback
		void ReleaseFileCallback(const cgltf_memory_options *, const cgltf_file_options *, void *data)
		{
			std::free(data);
		}

		/// Uvolnění dokumentu cgltf
		struct DataDeleter {
			void operator()(cgltf_data *data) const
			{
				cgltf_free(data);
			}
		};

		/// Dekóduje data URI s base64 (data:...;base64,...)
		std::vector<uint8_t> DecodeDataUri(const char *uri)
		{
			const char *comma = std::strchr(uri, ',');

			if (!comma || comma - uri < 7 || std::strncmp(comma - 7, ";base64", 7) != 0) {
				throw std::runtime_error("the data URI is not base64");
			}

			const char *base64 = comma + 1;
			size_t length = std::strlen(base64);

			while (length > 0 && base64[length - 1] == '=') {
				--length;
			}

			const size_t size = length * 6 / 8;

			if (size == 0) {
				return {};
			}

			cgltf_options options = {};
			void *decoded = nullptr;

			if (cgltf_load_buffer_base64(&options, size, base64, &decoded) != cgltf_result_success) {
				throw std::runtime_error("the data URI is not valid base64");
			}

			std::vector<uint8_t> result(static_cast<const uint8_t *>(decoded), static_cast<const uint8_t *>(decoded) + size);
			std::free(decoded);

			return result;
		}

		/// Převod dokumentu glTF na paměťový model scény; metody Load* naplňují jednotlivé části Scene
		class Loader
		{
		  public:
			/// @param data Načtený a zkontrolovaný dokument glTF (s načtenými vyrovnávacími pamětmi)
			/// @param directory Adresář dokumentu (pro externí obrázky)
			/// @param targetFormat Název výstupního formátu pro hlášení (musí přežít načítání)
			Loader(const cgltf_data &data, fs::path directory, const std::string &targetFormat) : data(data), directory(std::move(directory)), targetFormat(targetFormat)
			{
			}

			/// Provede načtení: zkontroluje rozšíření a načte materiály, meshe, uzly, skiny a animace
			Scene Run();

		  private:
			const cgltf_data &data;
			fs::path directory;
			const std::string &targetFormat; // název výstupního formátu pro hlášení o rozšířeních, která neumí vyjádřit
			Scene scene;
			std::map<size_t, int> imageIndex; // index obrázku v dokumentu -> index v Scene::images (-1 = nelze načíst)

			/// Index prvku v poli dokumentu (cgltf místo indexů používá ukazatele)
			template <typename T> static int IndexOf(const T *item, const T *first)
			{
				return static_cast<int>(item - first);
			}

			/// Přečte akcesor do pole floatů; počet složek musí odpovídat očekávání (what pojmenovává atribut v chybových hlášeních)
			std::vector<float> ReadFloats(const cgltf_accessor *accessor, size_t expectedComponents, const char *what) const;
			/// Přečte akcesor s indexy do pole 32bitových indexů
			std::vector<uint32_t> ReadIndices(const cgltf_accessor &accessor) const;
			/// Přečte data obrázku (z bufferView, data URI nebo externího souboru)
			std::vector<uint8_t> ReadImageData(const cgltf_image &src) const;
			/// Načte obrázek a vrátí jeho index v Scene::images; -1 = obrázek nelze použít
			int LoadImage(const cgltf_image *src);
			/// Vytvoří odkaz na texturu materiálu (obrázek, sada UV, KHR_texture_transform); slot slouží jen k hlášení
			TextureRef MakeTextureRef(const cgltf_texture_view &info, const std::string &materialName, const char *slot);
			/// Načte materiály (metallic-roughness, specular-glossiness, unlit, síla emise)
			void LoadMaterials();
			/// Načte meshe: každý primitiv se rozloží na seznam trojúhelníků
			void LoadMeshes();
			/// Načte jeden primitiv; vrací false, pokud ho nelze použít (nejde o trojúhelníky, chybí pozice nebo je prázdný)
			bool LoadPrimitive(const cgltf_primitive &src, const std::string &meshName, size_t primitiveIndex, Primitive &out);
			/// Načte uzly: rodiče, lokální matice, odkazy na mesh a skin a kořeny scény
			void LoadNodes();
			/// Načte skiny: klouby a inverzní bind matice
			void LoadSkins();
			/// Načte animace: kanály posunu, rotace a měřítka (kanály vah morph targets se přeskočí)
			void LoadAnimations();
			/// Zkontroluje povinná rozšíření glTF: ta, která mění jen vzhled, ohlásí varováním, ostatní nepodporovaná odmítne výjimkou
			void CheckExtensions() const;
		};

		std::vector<float> Loader::ReadFloats(const cgltf_accessor *accessor, size_t expectedComponents, const char *what) const
		{
			if (!accessor) {
				throw std::runtime_error(std::string(what) + ": the accessor is missing");
			}

			const size_t components = cgltf_num_components(accessor->type);

			if (components != expectedComponents) {
				throw std::runtime_error(std::string(what) + ": the accessor has " + std::to_string(components) + " components, " + std::to_string(expectedComponents) + " expected");
			}

			CheckAccessorSize(*accessor, what);

			const bool isSigned = accessor->component_type == cgltf_component_type_r_8 || accessor->component_type == cgltf_component_type_r_16;

			if (accessor->normalized && accessor->component_type == cgltf_component_type_r_32u) {
				throw std::runtime_error(std::string(what) + ": normalized unsigned int accessors are not allowed by glTF");
			}

			if (accessor->component_type == cgltf_component_type_invalid) {
				throw std::runtime_error(std::string(what) + ": unsupported accessor component type");
			}

			std::vector<float> values(accessor->count * expectedComponents);

			if (cgltf_accessor_unpack_floats(accessor, values.data(), values.size()) != values.size()) {
				throw std::runtime_error(std::string(what) + ": the accessor data cannot be read");
			}

			for (float &v : values) {

				if (!std::isfinite(v)) {
					throw std::runtime_error(std::string(what) + ": the accessor contains a value that is not finite");
				}

				// Normalizovaná celá čísla se znaménkem: nejmenší hodnota (-128, -32768) dává podle specifikace -1
				if (accessor->normalized && isSigned) {
					v = std::max(v, -1.0f);
				}
			}

			return values;
		}

		std::vector<uint32_t> Loader::ReadIndices(const cgltf_accessor &accessor) const
		{
			if (accessor.type != cgltf_type_scalar) {
				throw std::runtime_error("Indices: the accessor is not a scalar");
			}

			if (accessor.component_type != cgltf_component_type_r_8u && accessor.component_type != cgltf_component_type_r_16u && accessor.component_type != cgltf_component_type_r_32u) {
				throw std::runtime_error("Indices: unsupported component type (unsigned byte, short or int expected)");
			}

			CheckAccessorSize(accessor, "Indices");

			std::vector<uint32_t> indices(accessor.count);

			if (indices.empty()) {
				return indices;
			}

			// Řídký akcesor nebo akcesor bez bufferView cgltf_accessor_unpack_indices nečte: hodnoty přes floaty (indexy < MAX_ACCESSOR_COUNT jsou přesné)
			if (accessor.is_sparse || !accessor.buffer_view) {
				std::vector<float> values(accessor.count);

				if (cgltf_accessor_unpack_floats(&accessor, values.data(), values.size()) != values.size()) {
					throw std::runtime_error("Indices: the accessor data cannot be read");
				}

				std::transform(values.begin(), values.end(), indices.begin(), [](float v) { return static_cast<uint32_t>(v); });

				return indices;
			}

			if (cgltf_accessor_unpack_indices(&accessor, indices.data(), sizeof(uint32_t), indices.size()) != indices.size()) {
				throw std::runtime_error("Indices: the accessor data cannot be read");
			}

			return indices;
		}

		// -----------------------------------------------------------------------------------------------------------
		// Textury a materiály

		/// Cesta k externímu souboru z URI obrázku (po dekódování procent); prázdné URI a data URI cestu nemají
		std::optional<fs::path> ExternalUriPath(const std::string &uri)
		{
			if (uri.empty() || uri.compare(0, 5, "data:") == 0) {
				return std::nullopt;
			}

			return TextUtil::PathFromUtf8(TextUtil::PercentDecode(uri));
		}

		/// Zkopíruje barvu (RGB nebo RGBA) do pole
		template <size_t N> void CopyColor(const cgltf_float (&color)[N], float (&out)[N])
		{
			std::copy(color, color + N, out);
		}

		/// Přípona souboru podle obsahu (podpis souboru), jinak podle typu MIME nebo přípony v URI
		std::string DetectExtension(const std::vector<uint8_t> &data, const std::string &mime, const std::string &uri)
		{
			const auto starts = [&data](const char *magic, size_t length, size_t offset = 0) {
				return data.size() >= offset + length && std::equal(magic, magic + length, reinterpret_cast<const char *>(data.data()) + offset);
			};

			if (starts("\x89PNG\r\n\x1a\n", 8)) {
				return ".png";
			}

			if (starts("\xFF\xD8\xFF", 3)) {
				return ".jpg";
			}

			if (starts("DDS ", 4)) {
				return ".dds";
			}

			if (starts("RIFF", 4) && starts("WEBP", 4, 8)) {
				return ".webp";
			}

			if (starts("\xABKTX 20\xBB", 8)) {
				return ".ktx2";
			}

			if (starts("BM", 2)) {
				return ".bmp";
			}

			const std::string lowerMime = TextUtil::ToLowerAscii(mime);

			if (lowerMime == "image/png") {
				return ".png";
			}

			if (lowerMime == "image/jpeg" || lowerMime == "image/jpg") {
				return ".jpg";
			}

			if (lowerMime == "image/webp") {
				return ".webp";
			}

			if (lowerMime == "image/ktx2") {
				return ".ktx2";
			}

			if (const auto path = ExternalUriPath(uri)) {
				return TextUtil::ToLowerAscii(TextUtil::PathToUtf8(path->extension()));
			}

			return std::string();
		}

		std::vector<uint8_t> Loader::ReadImageData(const cgltf_image &src) const
		{
			if (src.buffer_view) {
				const uint8_t *bytes = cgltf_buffer_view_data(src.buffer_view);

				if (!bytes) {
					throw std::runtime_error("its buffer view has no data");
				}

				return std::vector<uint8_t>(bytes, bytes + src.buffer_view->size);
			}

			if (!src.uri || !*src.uri) {
				throw std::runtime_error("it has neither a URI nor a buffer view");
			}

			if (std::strncmp(src.uri, "data:", 5) == 0) {
				return DecodeDataUri(src.uri);
			}

			const std::string decoded = TextUtil::PercentDecode(src.uri);

			return ReadWholeFile(ResolveReference(this->directory, decoded), "the referenced file: " + decoded);
		}

		int Loader::LoadImage(const cgltf_image *src)
		{
			if (!src) {
				return -1;
			}

			const size_t docIndex = static_cast<size_t>(IndexOf(src, this->data.images));
			const auto cached = this->imageIndex.find(docIndex);

			if (cached != this->imageIndex.end()) {
				return cached->second;
			}

			const std::string name = Str(src->name);
			const std::string uri = Str(src->uri);
			Image image;

			// Nepoužitelný obrázek: varování a záznam do cache, aby se hlásil jen jednou
			const auto fail = [&](const std::string &problem) {
				Log::Warn("Image '" + (name.empty() ? std::to_string(docIndex) : name) + "' " + problem + " - materials using it are exported without the texture.");
				this->imageIndex[docIndex] = -1;

				return -1;
			};

			try {
				image.data = this->ReadImageData(*src);
			}
			catch (const std::exception &ex) {
				return fail(std::string("cannot be read (") + ex.what() + ")");
			}

			if (image.data.empty()) {
				return fail("is empty");
			}

			image.extension = DetectExtension(image.data, Str(src->mime_type), uri);

			if (!name.empty()) {
				image.name = name;
			}
			else if (const auto path = ExternalUriPath(uri)) {
				image.name = TextUtil::PathToUtf8(path->stem());
			}

			this->scene.images.push_back(std::move(image));
			const int index = static_cast<int>(this->scene.images.size() - 1);
			this->imageIndex[docIndex] = index;

			return index;
		}

		TextureRef Loader::MakeTextureRef(const cgltf_texture_view &info, const std::string &materialName, const char *slot)
		{
			TextureRef ref;

			if (!info.texture) {
				return ref;
			}

			ref.texCoord = static_cast<size_t>(std::max(info.texcoord, 0));

			if (info.has_transform) {
				const cgltf_texture_transform &tt = info.transform;
				ref.hasTransform = true;
				ref.offset[0] = tt.offset[0];
				ref.offset[1] = tt.offset[1];
				ref.rotation = tt.rotation;
				ref.scale[0] = tt.scale[0];
				ref.scale[1] = tt.scale[1];

				if (tt.has_texcoord) {
					ref.texCoord = static_cast<size_t>(std::max(tt.texcoord, 0));
				}
			}

			if (!info.texture->image) {
				Log::Warn("Material '" + materialName + "': the " + slot + " texture has no image (an unsupported texture extension?) - exported without it.");

				return ref;
			}

			ref.image = this->LoadImage(info.texture->image);

			return ref;
		}

		void Loader::LoadMaterials()
		{
			for (size_t i = 0; i < this->data.materials_count; ++i) {
				const cgltf_material &src = this->data.materials[i];
				Material m;
				m.name = Str(src.name);

				const cgltf_pbr_metallic_roughness &pbr = src.pbr_metallic_roughness;
				CopyColor(pbr.base_color_factor, m.baseColor);
				m.metallic = pbr.metallic_factor;
				m.roughness = pbr.roughness_factor;
				CopyColor(src.emissive_factor, m.emissive);
				m.alphaMode = src.alpha_mode == cgltf_alpha_mode_blend ? AlphaMode::Blend : (src.alpha_mode == cgltf_alpha_mode_mask ? AlphaMode::Mask : AlphaMode::Opaque);
				m.alphaCutoff = src.alpha_cutoff;
				m.doubleSided = src.double_sided != 0;
				m.unlit = src.unlit != 0;

				if (src.has_emissive_strength) {
					const double factor = src.emissive_strength.emissive_strength;

					if (std::isfinite(factor) && factor >= 0.0) {

						for (float &c : m.emissive) {
							c = static_cast<float>(c * factor);
						}
					}
				}

				m.baseColorTexture = this->MakeTextureRef(pbr.base_color_texture, m.name, "base color");
				m.normalTexture = this->MakeTextureRef(src.normal_texture, m.name, "normal");
				m.emissiveTexture = this->MakeTextureRef(src.emissive_texture, m.name, "emissive");
				m.metallicRoughnessTexture = this->MakeTextureRef(pbr.metallic_roughness_texture, m.name, "metallic-roughness");
				m.occlusionTexture = this->MakeTextureRef(src.occlusion_texture, m.name, "occlusion");

				if (src.has_pbr_specular_glossiness) {
					const cgltf_pbr_specular_glossiness &sg = src.pbr_specular_glossiness;
					m.specularGlossiness = true;
					CopyColor(sg.diffuse_factor, m.baseColor);
					CopyColor(sg.specular_factor, m.specular);
					m.glossiness = sg.glossiness_factor;
					m.baseColorTexture = this->MakeTextureRef(sg.diffuse_texture, m.name, "diffuse");
					m.specularGlossinessTexture = this->MakeTextureRef(sg.specular_glossiness_texture, m.name, "specular-glossiness");
				}

				this->scene.materials.push_back(std::move(m));
			}
		}

		// -----------------------------------------------------------------------------------------------------------
		// Geometrie

		bool Loader::LoadPrimitive(const cgltf_primitive &src, const std::string &meshName, size_t primitiveIndex, Primitive &out)
		{
			const std::string label = "Mesh '" + meshName + "' primitive " + std::to_string(primitiveIndex);

			if (src.type != cgltf_primitive_type_triangles && src.type != cgltf_primitive_type_triangle_strip && src.type != cgltf_primitive_type_triangle_fan) {
				Log::Warn(label + " is not made of triangles (points or lines) - skipped.");

				return false;
			}

			const cgltf_accessor *position = cgltf_find_accessor(&src, cgltf_attribute_type_position, 0);

			if (!position) {
				Log::Warn(label + " has no positions - skipped.");

				return false;
			}

			if (src.targets_count > 0) {
				++this->scene.morphTargetPrimitives;
			}

			out.positions = this->ReadFloats(position, 3, "POSITION");
			out.vertexCount = out.positions.size() / 3;

			if (out.vertexCount == 0) {
				return false;
			}

			const auto optional = [&](cgltf_attribute_type type, cgltf_int set, const char *name, size_t components, std::vector<float> &target) {
				const cgltf_accessor *accessor = cgltf_find_accessor(&src, type, set);

				if (!accessor) {
					return;
				}

				target = this->ReadFloats(accessor, components, name);

				if (target.size() != out.vertexCount * components) {
					throw std::runtime_error(label + ": the attribute " + name + " has a different number of vertices than POSITION");
				}
			};

			optional(cgltf_attribute_type_normal, 0, "NORMAL", 3, out.normals);
			optional(cgltf_attribute_type_tangent, 0, "TANGENT", 4, out.tangents);
			optional(cgltf_attribute_type_texcoord, 0, "TEXCOORD_0", 2, out.texCoords);

			// Barvy: vec3 nebo vec4
			if (const cgltf_accessor *color = cgltf_find_accessor(&src, cgltf_attribute_type_color, 0)) {
				const bool rgb = color->type == cgltf_type_vec3;
				const std::vector<float> raw = this->ReadFloats(color, rgb ? 3 : 4, "COLOR_0");

				if (raw.size() != out.vertexCount * (rgb ? 3 : 4)) {
					throw std::runtime_error(label + ": the attribute COLOR_0 has a different number of vertices than POSITION");
				}

				out.colors.resize(out.vertexCount * 4);

				for (size_t v = 0; v < out.vertexCount; ++v) {

					for (size_t c = 0; c < 4; ++c) {
						out.colors[v * 4 + c] = (c < 3 || !rgb) ? raw[v * (rgb ? 3 : 4) + c] : 1.0f;
					}
				}
			}

			// Kosti: až dvě sady po čtyřech vlivech, zůstane čtyři nejsilnější
			const auto hasSet = [&src](cgltf_int set) {
				return cgltf_find_accessor(&src, cgltf_attribute_type_joints, set) && cgltf_find_accessor(&src, cgltf_attribute_type_weights, set);
			};

			if (hasSet(0)) {
				std::vector<float> joints[2], weights[2];
				optional(cgltf_attribute_type_joints, 0, "JOINTS_0", 4, joints[0]);
				optional(cgltf_attribute_type_weights, 0, "WEIGHTS_0", 4, weights[0]);

				if (hasSet(1)) {
					optional(cgltf_attribute_type_joints, 1, "JOINTS_1", 4, joints[1]);
					optional(cgltf_attribute_type_weights, 1, "WEIGHTS_1", 4, weights[1]);
				}

				out.joints.assign(out.vertexCount * 4, 0);
				out.weights.assign(out.vertexCount * 4, 0.0f);

				for (size_t v = 0; v < out.vertexCount; ++v) {
					std::pair<float, uint32_t> influences[8];
					size_t count = 0;

					for (size_t set = 0; set < 2; ++set) {

						if (joints[set].empty()) {
							continue;
						}

						for (size_t c = 0; c < 4; ++c) {
							const float weight = weights[set][v * 4 + c];

							if (weight > 0.0f) {
								influences[count++] = {weight, static_cast<uint32_t>(joints[set][v * 4 + c])};
							}
						}
					}

					std::stable_sort(influences, influences + count, [](const auto &a, const auto &b) { return a.first > b.first; });

					if (count > 4) {
						++out.extraInfluences;
						count = 4;
					}

					float sum = 0.0f;

					for (size_t c = 0; c < count; ++c) {
						sum += influences[c].first;
					}

					if (count == 0 || !(sum > 0.0f)) {
						out.weights[v * 4] = 1.0f; // vrchol bez vlivu: pevně na první kost
						continue;
					}

					for (size_t c = 0; c < count; ++c) {
						out.joints[v * 4 + c] = influences[c].second;
						out.weights[v * 4 + c] = influences[c].first / sum;
					}
				}
			}

			// Trojúhelníky
			std::vector<uint32_t> indices;

			if (src.indices) {
				indices = this->ReadIndices(*src.indices);
			}
			else {
				indices.resize(out.vertexCount);

				for (size_t i = 0; i < indices.size(); ++i) {
					indices[i] = static_cast<uint32_t>(i);
				}
			}

			for (const uint32_t index : indices) {

				if (index >= out.vertexCount) {
					throw std::runtime_error(label + " refers to the vertex " + std::to_string(index) + " but has only " + std::to_string(out.vertexCount));
				}
			}

			const auto addTriangle = [&out](uint32_t a, uint32_t b, uint32_t c) {
				if (a != b && b != c && a != c) {
					out.triangles.push_back(a);
					out.triangles.push_back(b);
					out.triangles.push_back(c);
				}
			};

			if (src.type == cgltf_primitive_type_triangles) {

				for (size_t i = 0; i + 2 < indices.size(); i += 3) {
					addTriangle(indices[i], indices[i + 1], indices[i + 2]);
				}
			}
			else if (src.type == cgltf_primitive_type_triangle_strip) {

				for (size_t i = 0; i + 2 < indices.size(); ++i) {

					// Každý druhý trojúhelník pruhu má opačné pořadí, aby zůstalo vinutí
					if ((i & 1) == 0) {
						addTriangle(indices[i], indices[i + 1], indices[i + 2]);
					}
					else {
						addTriangle(indices[i + 1], indices[i], indices[i + 2]);
					}
				}
			}
			else {

				for (size_t i = 1; i + 1 < indices.size(); ++i) {
					addTriangle(indices[0], indices[i], indices[i + 1]);
				}
			}

			if (out.triangles.empty()) {
				Log::Detail(label + " has no triangles - skipped.");

				return false;
			}

			if (src.material) {
				out.material = IndexOf(src.material, this->data.materials);
			}

			return true;
		}

		void Loader::LoadMeshes()
		{
			for (size_t m = 0; m < this->data.meshes_count; ++m) {
				const cgltf_mesh &src = this->data.meshes[m];
				Mesh mesh;
				mesh.name = Str(src.name);

				for (size_t p = 0; p < src.primitives_count; ++p) {
					Primitive primitive;

					if (this->LoadPrimitive(src.primitives[p], mesh.name.empty() ? std::to_string(m) : mesh.name, p, primitive)) {
						mesh.primitives.push_back(std::move(primitive));
					}
				}

				this->scene.meshes.push_back(std::move(mesh));
			}
		}

		// -----------------------------------------------------------------------------------------------------------
		// Uzly, skiny a animace

		void Loader::LoadNodes()
		{
			this->scene.nodes.resize(this->data.nodes_count);

			for (size_t i = 0; i < this->data.nodes_count; ++i) {
				const cgltf_node &src = this->data.nodes[i];
				Node &node = this->scene.nodes[i];
				node.name = Str(src.name);

				if (src.has_matrix) {

					for (size_t k = 0; k < 16; ++k) {
						node.local[k] = static_cast<double>(src.matrix[k]);
					}

					MathUtil::Decompose(node.local, node.translation, node.rotation, node.scale);
				}
				else {
					node.translation = {src.translation[0], src.translation[1], src.translation[2]};
					node.rotation = MathUtil::NormalizeQuat({src.rotation[0], src.rotation[1], src.rotation[2], src.rotation[3]});
					node.scale = {src.scale[0], src.scale[1], src.scale[2]};
					node.local = MathUtil::Compose(node.translation, node.rotation, node.scale);
				}

				if (!MathUtil::IsFinite(node.local)) {
					throw std::runtime_error("Node " + std::to_string(i) + " has a transformation that is not finite");
				}

				if (src.mesh) {
					node.mesh = IndexOf(src.mesh, this->data.meshes);
				}

				if (src.skin) {
					node.skin = IndexOf(src.skin, this->data.skins);
				}

				for (size_t c = 0; c < src.children_count; ++c) {
					node.children.push_back(IndexOf(src.children[c], this->data.nodes));
				}
			}

			for (size_t i = 0; i < this->scene.nodes.size(); ++i) {

				for (const int child : this->scene.nodes[i].children) {
					Node &c = this->scene.nodes[static_cast<size_t>(child)];

					if (c.parent >= 0 || static_cast<size_t>(child) == i) {
						throw std::runtime_error("Node " + std::to_string(child) + " has more than one parent or is its own parent");
					}

					c.parent = static_cast<int>(i);
				}
			}

			// Cyklus v hierarchii: cesta k rodičům by se nikdy neskončila
			for (size_t i = 0; i < this->scene.nodes.size(); ++i) {
				int current = static_cast<int>(i);
				size_t steps = 0;

				while (current >= 0) {

					if (++steps > this->scene.nodes.size()) {
						throw std::runtime_error("The node hierarchy contains a cycle");
					}

					current = this->scene.nodes[static_cast<size_t>(current)].parent;
				}
			}

			// Vybraná scéna: výchozí, jinak první; bez scén všechny kořeny
			const cgltf_scene *selected = this->data.scene ? this->data.scene : (this->data.scenes_count > 0 ? &this->data.scenes[0] : nullptr);

			if (selected) {
				this->scene.name = Str(selected->name);

				for (size_t n = 0; n < selected->nodes_count; ++n) {
					this->scene.roots.push_back(IndexOf(selected->nodes[n], this->data.nodes));
				}
			}
			else {

				for (size_t i = 0; i < this->scene.nodes.size(); ++i) {

					if (this->scene.nodes[i].parent < 0) {
						this->scene.roots.push_back(static_cast<int>(i));
					}
				}
			}
		}

		void Loader::LoadSkins()
		{
			for (size_t s = 0; s < this->data.skins_count; ++s) {
				const cgltf_skin &src = this->data.skins[s];
				Skin skin;
				skin.name = Str(src.name);

				for (size_t j = 0; j < src.joints_count; ++j) {
					skin.joints.push_back(IndexOf(src.joints[j], this->data.nodes));
				}

				skin.inverseBind.assign(skin.joints.size(), MathUtil::Identity());

				if (src.inverse_bind_matrices) {
					const std::vector<float> values = this->ReadFloats(src.inverse_bind_matrices, 16, "inverseBindMatrices");

					if (values.size() < skin.joints.size() * 16) {
						throw std::runtime_error("Skin '" + skin.name + "' has fewer inverse bind matrices than joints");
					}

					for (size_t j = 0; j < skin.joints.size(); ++j) {

						for (size_t k = 0; k < 16; ++k) {
							skin.inverseBind[j][k] = static_cast<double>(values[j * 16 + k]);
						}
					}
				}

				this->scene.skins.push_back(std::move(skin));
			}
		}

		void Loader::LoadAnimations()
		{
			for (size_t a = 0; a < this->data.animations_count; ++a) {
				const cgltf_animation &src = this->data.animations[a];
				Animation animation;
				animation.name = Str(src.name);

				for (size_t c = 0; c < src.channels_count; ++c) {
					const cgltf_animation_channel &channel = src.channels[c];
					const cgltf_animation_path_type path = channel.target_path;

					if (!channel.target_node || (path != cgltf_animation_path_type_translation && path != cgltf_animation_path_type_rotation && path != cgltf_animation_path_type_scale)) {
						++this->scene.skippedChannels;
						continue;
					}

					const std::string label = "Animation " + std::to_string(a) + " ('" + animation.name + "')";
					const cgltf_animation_sampler *sampler = channel.sampler;

					if (!sampler || !sampler->input || !sampler->output) {
						throw std::runtime_error(label + ": a channel has no sampler or the sampler has no input or output");
					}

					Channel out;
					out.node = IndexOf(channel.target_node, this->data.nodes);
					out.path = path == cgltf_animation_path_type_translation ? Path::Translation : (path == cgltf_animation_path_type_rotation ? Path::Rotation : Path::Scale);
					out.interpolation = sampler->interpolation == cgltf_interpolation_type_step ? Interpolation::Step : (sampler->interpolation == cgltf_interpolation_type_cubic_spline ? Interpolation::CubicSpline : Interpolation::Linear);

					const size_t stride = out.path == Path::Rotation ? 4 : 3;

					out.times = this->ReadFloats(sampler->input, 1, "animation input");
					out.values = this->ReadFloats(sampler->output, stride, "animation output");

					const size_t expected = out.times.size() * stride * (out.interpolation == Interpolation::CubicSpline ? 3 : 1);

					if (out.times.empty() || out.values.size() != expected || (out.interpolation == Interpolation::CubicSpline && out.times.size() < 2)) {
						Log::Warn(label + ": a channel has inconsistent data (" + std::to_string(out.times.size()) + " times, " + std::to_string(out.values.size()) + " values) - skipped.");
						++this->scene.skippedChannels;
						continue;
					}

					if (!std::is_sorted(out.times.begin(), out.times.end())) {
						Log::Warn(label + ": a channel has key times that do not increase - skipped.");
						++this->scene.skippedChannels;
						continue;
					}

					animation.channels.push_back(std::move(out));
				}

				this->scene.animations.push_back(std::move(animation));
			}
		}

		void Loader::CheckExtensions() const
		{
			static const std::set<std::string> supported = {
				"KHR_texture_transform", "KHR_materials_unlit", "KHR_materials_pbrSpecularGlossiness", "KHR_materials_emissive_strength", "KHR_mesh_quantization",
			};

			// Rozšíření, která mění jen vzhled nebo přidávají věci mimo geometrii (světla, varianty a podrobnosti materiálů): když je soubor
			// označí za povinná, cílový formát o ně přijde, ale model se převést dá. Cokoli jiného (komprese geometrie, jiné formáty textur) se odmítne.
			static const std::set<std::string> appearanceOnly = {
				"KHR_lights_punctual", "KHR_materials_variants", "KHR_materials_ior", "KHR_materials_specular", "KHR_materials_clearcoat", "KHR_materials_sheen",
				"KHR_materials_transmission", "KHR_materials_volume", "KHR_materials_iridescence", "KHR_materials_anisotropy", "KHR_materials_dispersion",
				"KHR_materials_diffuse_transmission", "KHR_materials_volume_scatter", "KHR_xmp_json_ld",
			};

			const std::set<std::string> required(this->data.extensions_required, this->data.extensions_required + this->data.extensions_required_count);

			for (const std::string &name : required) {

				if (supported.find(name) != supported.end()) {
					continue;
				}

				if (appearanceOnly.find(name) == appearanceOnly.end()) {
					throw std::runtime_error("The file requires the extension " + name + ", which is not supported");
				}

				Log::Warn("The file requires the extension " + name + ", which " + targetFormat + " cannot express - it is ignored (the geometry, skeleton and animations are converted).");
			}

			const std::set<std::string> used(this->data.extensions_used, this->data.extensions_used + this->data.extensions_used_count);

			for (const std::string &name : used) {

				if (supported.find(name) == supported.end() && required.find(name) == required.end()) {
					Log::Detail("The extension " + name + " is used by the file but not supported - ignored.");
				}
			}
		}

		Scene Loader::Run()
		{
			this->CheckExtensions();
			this->LoadMaterials();
			this->LoadMeshes();
			this->LoadNodes();
			this->LoadSkins();
			this->LoadAnimations();

			return std::move(this->scene);
		}
	}

	Scene Load(const fs::path &path, const std::string &targetFormat)
	{
		std::error_code ec;

		if (!fs::is_regular_file(path, ec)) {
			throw std::runtime_error("The input file does not exist: " + TextUtil::PathToUtf8(path));
		}

		const std::string label = TextUtil::PathToUtf8(path);

		// Obsah souboru musí žít stejně dlouho jako dokument cgltf (u GLB na něj ukazuje vyrovnávací paměť BIN)
		const std::vector<uint8_t> content = ReadWholeFile(path, label);

		FileContext context;
		context.directory = path.has_parent_path() ? path.parent_path() : fs::path(".");

		cgltf_options options = {};
		options.file.read = &ReadFileCallback;
		options.file.release = &ReleaseFileCallback;
		options.file.user_data = &context;

		// GLB nebo glTF (JSON) pozná cgltf podle podpisu "glTF", přípona nerozhoduje
		cgltf_data *raw = nullptr;
		cgltf_result result = cgltf_parse(&options, content.data(), content.size(), &raw);
		const std::unique_ptr<cgltf_data, DataDeleter> data(raw);

		if (result != cgltf_result_success) {
			throw std::runtime_error("Unable to read " + label + ": " + ResultText(result));
		}

		// Cesta bez lomítka: cgltf pak předá ReadFileCallback samotné URI (dekódované), adresář doplní callback
		result = cgltf_load_buffers(&options, data.get(), "model.gltf");

		if (result != cgltf_result_success) {
			throw std::runtime_error(context.error.empty() ? std::string("Unable to load the buffers of the file: ") + ResultText(result) : context.error);
		}

		result = cgltf_validate(data.get());

		if (result != cgltf_result_success) {
			throw std::runtime_error(std::string("The file is not valid glTF: ") + ResultText(result));
		}

		Loader loader(*data, context.directory, targetFormat);

		return loader.Run();
	}
}
