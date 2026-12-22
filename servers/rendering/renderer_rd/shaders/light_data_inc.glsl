#define LIGHT_BAKE_DISABLED 0
#define LIGHT_BAKE_STATIC 1
#define LIGHT_BAKE_DYNAMIC 2

#define LIGHT_ATTENUATION_DEFAULT 0
#define LIGHT_ATTENUATION_SOURCE_RADIUS 1

// LIGHT_ATTENUATION_SOURCE_RADIUS: inverse square from a sphere of radius `source_radius` (the light's
// size), capped at 1 inside it (1 / max(d^2, 1e-4) when the radius is 0), times a linear window that
// reaches 0 at the range: min(1, r^2 / d^2) * (1 - min(d / range, 1)).
float get_omni_source_radius_attenuation(float distance, float inv_range, float source_radius) {
	float d2 = distance * distance;
	float r2 = source_radius * source_radius;
	float falloff = r2 > 0.0 ? r2 / max(d2, r2) : 1.0 / max(d2, 0.0001);
	return falloff * (1.0 - min(distance * inv_range, 1.0));
}

// The sine squared of the half-angle the source sphere subtends at `distance` (LIGHT_ATTENUATION_SOURCE_RADIUS,
// the same r^2 / max(d^2, r^2) as its falloff): 0 for a light without a source radius.
float get_omni_source_sin2(float distance, float source_radius) {
	float r2 = source_radius * source_radius;
	return r2 > 0.0 ? r2 / max(distance * distance, r2) : 0.0;
}

// The N.L of a sphere light: the irradiance of a uniform sphere of angular size `sin2` (get_omni_source_sin2) on a
// surface at cosine `NdotL` from its center, divided by sin2 (the falloff already has it). It is max(NdotL, 0)
// while the whole sphere is above the horizon; across it, the exact integral (Snyder 1996, "Area light sources for
// real-time graphics"; Lagarde and de Rousiers 2014, "Moving Frostbite to PBR", 4.7.2), so a surface beside a large
// source near it is lit by the part of the sphere it sees. On the sphere (sin2 1) it is (1 + NdotL) / 2.
float light_sphere_ndl(float NdotL, float sin2) {
	if (sin2 <= 0.0 || NdotL * NdotL > sin2) {
		return max(NdotL, 0.0);
	}
	float c = clamp(NdotL, -0.9999, 0.9999);
	float s = sqrt(1.0 - c * c);
	float x = sqrt(max(1.0 / sin2 - 1.0, 0.0));
	float y = clamp(-x * c / s, -1.0, 1.0);
	float z = s * sqrt(1.0 - y * y);
	float e = ((c * acos(y) - x * z) * sin2 + atan(z, x)) * (1.0 / 3.14159265358979323846);
	return max(e, 0.0) / sin2;
}

struct LightData { //this structure needs to be as packed as possible
	vec3 position;
	float inv_radius;

	vec3 direction;
	float size;

	vec3 color;
	float attenuation;

	mediump vec3 area_width;
	float cone_attenuation; // area lights: 1 / (range + diagonal/2)

	mediump vec3 area_height;
	float cone_angle; // area lights: max mipmaps

	float specular_amount;
	float shadow_opacity;
	uint attenuation_mode; // LIGHT_ATTENUATION_*; omni only.
	float pad;

	vec4 atlas_rect; // rect in the shadow atlas
	mat4 shadow_matrix;
	float shadow_bias;
	float shadow_normal_bias;
	float transmittance_bias;
	float soft_shadow_size; // for spot, it's the size in uv coordinates of the light, for omni it's the span angle
	float soft_shadow_scale; // scales the shadow kernel for blurrier shadows
	uint mask;
	float volumetric_fog_energy;
	uint bake_mode;
	vec4 projector_rect; //projector rect in srgb decal atlas
};

#define REFLECTION_AMBIENT_DISABLED 0
#define REFLECTION_AMBIENT_ENVIRONMENT 1
#define REFLECTION_AMBIENT_COLOR 2

struct ReflectionData {
	vec3 box_extents;
	float index;
	vec3 box_offset;
	uint mask;
	vec3 ambient; // ambient color
	float intensity;
	float blend_distance;
	bool exterior;
	bool box_project;
	uint ambient_mode;
	float exposure_normalization;
	float pad0;
	float pad1;
	float pad2;
	//0-8 is intensity,8-9 is ambient, mode
	mat4 local_matrix; // up to here for spot and omni, rest is for directional
	// notes: for ambientblend, use distance to edge to blend between already existing global environment
};

struct DirectionalLightData {
	vec3 direction;
	float energy; // needs to be highp to avoid NaNs being created with high energy values (i.e. when using physical light units and over-exposing the image)
	vec3 color;
	float size;
	float specular;
	uint mask;
	float softshadow_angle;
	float soft_shadow_scale;
	bool blend_splits;
	float shadow_opacity;
	float fade_from;
	float fade_to;
	uvec2 pad;
	uint bake_mode;
	float volumetric_fog_energy;
	vec4 shadow_bias;
	vec4 shadow_normal_bias;
	vec4 shadow_transmittance_bias;
	vec4 shadow_z_range;
	vec4 shadow_range_begin;
	vec4 shadow_split_offsets;
	mat4 shadow_matrix1;
	mat4 shadow_matrix2;
	mat4 shadow_matrix3;
	mat4 shadow_matrix4;
	vec2 uv_scale1;
	vec2 uv_scale2;
	vec2 uv_scale3;
	vec2 uv_scale4;
	// The first split in its small box, in directional_shadow_kept_atlas (DirectionalLight3D.set_close_split).
	mat4 shadow_close_matrix;
	float shadow_close_weight; // against the light's own first split (0: not drawn)
	float shadow_close_split; // where it ends
	float shadow_close_bias;
	float shadow_close_normal_bias;
};
