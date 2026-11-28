/* Surface materials stay off in renderer fixtures that do not link
 * surface_materials.cpp: gpu_render.c's gate reads 0 and nothing is fed. */
volatile int g_surface_materials_active;
void surface_materials_init_from_env(void) {}
void surface_materials_set_renderer_supported(int on) { (void)on; }
void surface_note_upload_vram(int x, int y, int w, int h, const uint16_t *v) { (void)x; (void)y; (void)w; (void)h; (void)v; }
void surface_note_upload(int x, int y, int w, int h, const uint16_t *d) { (void)x; (void)y; (void)w; (void)h; (void)d; }
void surface_note_vram_write(int x, int y, int w, int h) { (void)x; (void)y; (void)w; (void)h; }
int surface_classify_prim(uint16_t texpage, uint16_t clut_x, uint16_t clut_y, const int lim[4],
                          const uint16_t *vram, int x0, int y0, int x1, int y1, int observe) {
    (void)texpage; (void)clut_x; (void)clut_y; (void)lim; (void)vram;
    (void)x0; (void)y0; (void)x1; (void)y1; (void)observe;
    return 0;
}
void surface_frame_end(void) {}
float surface_material_uniforms(float *a, float *b, float *c) { (void)a; (void)b; (void)c; return 0.0f; }
