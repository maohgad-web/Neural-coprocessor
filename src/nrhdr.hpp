// MGPU Bridge - the scRGB/linear-HDR colour bridge around DLSS-NR (feature 18).
//
// WHY THIS EXISTS
// DLSS-NR is shown a picture, not the scene: the reference implementation
// (OptiScaler's dlssnr pass) encodes a linear-HDR frame into a display-referred
// proxy (linear / white point) and decodes the model's answer back, because the
// model's training range is a tone-mapped [0,1] image. A scRGB FP16 chain
// (DXGI_FORMAT_R16G16B16A16_FLOAT) hands the model scene-linear values with
// highlights several times 1.0 and no 203-nit reference white. KCD2 HDR is
// exactly that case: the stream arms, the model evaluates, and the picture comes
// out tinted and blotchy - the signature of an out-of-distribution input, not of
// a broken transport.
//
// WHAT THIS DOES
//   encode: proxy = sRGB(SoftKnee(scene_linear / whitePoint))   (full frame, FP16)
//   the existing NRS downsample reads the proxy, so the model sees a
//   display-referred, gamma-encoded [0,1] image - the space an SDR game buffer
//   carries and the space the model was trained on.
//   decode: approx_linear = sRGB^-1(proxy) * whitePoint
//           applied to the model's input AND output BEFORE the existing
//           residual composite, so the composite's anchor (the untouched native
//           frame) and the residual are in the same units.
// SoftKnee is the reference implementation's DEFAULT shoulder (OptiScaler
// Config.h: DlssNrReversibleMode = 0): display values above 0.75 are rolled off
// on luminance and the peak is brought to 1 without moving hue. It is
// forward-only; the reference's composed path also does not invert it (only its
// optional replace mode inverts the Neutwo variant, which has a pole at 1).
// The sRGB OETF is the part the DLSS Programming Guide §3.1.2 requires of an LDR
// input: perceptually linear, not linear light.
// The NRS residual math itself is untouched: the resolve keeps reading
// smallInput/smallOutput, only the textures bound there are the decoded ones.
//
// GATING (the rule for every new path: key absent = behaviour unchanged)
//   NrHdrScrgb=auto      the default when the key is absent: on for
//                        R16G16B16A16_FLOAT (scRGB), off for every other format.
//                        A player never has to set or understand it.
//   NrHdrScrgb=1         explicit on (fmt 10 only; other formats log OFF)
//   NrHdrScrgb=0         explicit off; no texture, no dispatch, no change.
//   NrHdrWhiteNits=203   the reference white the model is normalised against
//                       (BT.2408; 203 nits = 1.0 in scRGB's 80-nit units, so
//                       the scale is 203/80 = 2.5375). Clamped to 80..1000.
//
// Only DXGI_FORMAT_R16G16B16A16_FLOAT takes this path. Every 4 B/px format
// (24/26/28/29/87/88) is refused before a texture is created, so SDR and
// HDR10 runs are byte-for-byte the old run.
#pragma once

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace mgpu::nrhdr
{
// Called once from stream_nr_create, after the NRS scratch exists and before
// CreateFeature. Reads its own keys. Never fails the arm: false means the
// bridge is off and the stream runs exactly as before.
bool arm(ID3D12Device *dev, unsigned width, unsigned height,
         unsigned work_w, unsigned work_h, unsigned format);

// True only when the bridge is armed AND the work extent still matches the
// textures it built. A live NRScale change makes this false rather than
// rebuilding: the old textures may still be referenced by submitted work.
bool ready(unsigned work_w, unsigned work_h);
bool armed();   // true even when the work extent has since changed (ready() false)

// Live white point (simple panel). Clamped to 80..1000 nits; the next encode and
// the next decode use it. 203 is BT.2408's SDR reference white; 80 is scRGB's
// 80-nit unit (scene/1.0, a diagnostic value, not a white point).
void  set_white_nits(float nits);
float white_nits();

// Record the three scale dispatches. `parity` is 0 or 1 and selects a disjoint
// descriptor set, so frame N+1 cannot rewrite the descriptors frame N's list
// still reads. `src` must already be in NON_PIXEL_SHADER_RESOURCE.
void encode(ID3D12GraphicsCommandList *cl, unsigned parity, ID3D12Resource *src);
void decode_input(ID3D12GraphicsCommandList *cl, unsigned parity, ID3D12Resource *src);
void decode_output(ID3D12GraphicsCommandList *cl, unsigned parity, ID3D12Resource *src);

ID3D12Resource *proxy();       // the full-frame model input (proxy space)
ID3D12Resource *linear_input();  // the model's input, decoded back to linear
ID3D12Resource *linear_output(); // the model's output, decoded back to linear

void release();
}
