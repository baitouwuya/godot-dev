// Account for the SRV dimension, not just its layer count. Even one slice of
// a D3D12 array is an array SRV. Bind whole inputs and select the eye here.
#ifdef USE_MULTIVIEW
#define FETCH_COORD ivec3(pixel, int(params.view_index))
#ifdef MULTISAMPLED
#define GBUFFER_TEXTURE texture2DMSArray
#define GBUFFER_UINT utexture2DMSArray
#else
#define GBUFFER_TEXTURE texture2DArray
#define GBUFFER_UINT utexture2DArray
#endif
#else
#define FETCH_COORD pixel
#ifdef MULTISAMPLED
#define GBUFFER_TEXTURE texture2DMS
#define GBUFFER_UINT utexture2DMS
#else
#define GBUFFER_TEXTURE texture2D
#define GBUFFER_UINT utexture2D
#endif
#endif
#ifdef MULTISAMPLED
#define FETCH(t) texelFetch(t, FETCH_COORD, int(params.sample_index))
#else
#define FETCH(t) texelFetch(t, FETCH_COORD, 0)
#endif
