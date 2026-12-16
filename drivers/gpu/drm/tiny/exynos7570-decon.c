// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exynos 7570 DECON DRM/KMS driver.
 *
 * S-Boot has already brought up DECON, the MIPI-DSI link, the DSI PHY and the
 * panel, and keeps scanning out of the framebuffer.  The mainline clock and
 * power-domain drivers for this SoC do not exist yet, so the boot loader state
 * is kept alive with clk_ignore_unused/pd_ignore_unused.  This driver therefore
 * only takes over DECON's window 0: it never resets DECON, never reprograms the
 * video timings and never touches DSI, the PHY, clocks or power.
 *
 * The only thing userspace needs is a KMS device that can flip between dma-bufs,
 * which is what this driver provides.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/interrupt.h>
#include <linux/irq.h>

#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_drv.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modes.h>
#include <drm/drm_module.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>

#include <video/display_timing.h>
#include <video/of_display_timing.h>
#include <video/videomode.h>


/* Register offsets, from the vendor regs-decon.h for DECON v4 (7570/7870). */
#define VIDCON0			0x0000
#define SHADOWCON		0x0030
#define WINCON(_win)		(0x0050 + (_win) * 4)
#define VIDW_ADD0(_win)		(0x0880 + (_win) * 0x10)
#define VIDW_WHOLE_X(_win)	(0x0130 + (_win) * 8)
#define VIDW_WHOLE_Y(_win)	(0x0134 + (_win) * 8)
#define VIDW_OFFSET_X(_win)	(0x0170 + (_win) * 8)
#define VIDW_OFFSET_Y(_win)	(0x0174 + (_win) * 8)
#define VIDOSD_A(_win)		(0x0230 + (_win) * 0x20)
#define VIDOSD_B(_win)		(0x0234 + (_win) * 0x20)
#define VIDINTCON0		0x0500
#define VIDINTCON1		0x0504
#define DECON_UPDATE		0x0710

#define VIDCON0_ENVID		BIT(1)
#define VIDCON0_ENVID_F		BIT(0)

#define WINCON_ENWIN		BIT(0)
#define WINCON_BPPMODE_MASK	(0xf << 2)
#define WINCON_BPPMODE(_bpp)	((_bpp) << 2)

/* 7570 protects window n with bit 8 + n (decon7 uses 10 + n). */
#define SHADOWCON_WIN_PROTECT(_win)	BIT(8 + (_win))

#define VIDOSD_B_X(_x)		(((_x) & 0x1fff) << 13)
#define VIDOSD_B_Y(_y)		((_y) & 0x1fff)

#define VIDINTCON0_INT_ENABLE		BIT(0)
#define VIDINTCON0_INT_FRAME		BIT(11)
#define VIDINTCON0_FRAMESEL0_VSYNC	BIT(15)
#define VIDINTCON0_FRAMESEL0_MASK	(0x3 << 15)
#define VIDINTCON1_INT_FRAME		BIT(1)

#define DECON_UPDATE_STANDALONE_F	BIT(0)

struct decon_drm {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	void __iomem *regs;
	struct drm_display_mode mode;
	/* Last buffer seen by DECON; its memory must stay allocated while the
	 * window still scans it, or the panel shows recycled memory when the
	 * compositor exits before the next one takes over. */
	struct drm_framebuffer *last_fb;
	struct backlight_device *bl;
};

#define to_decon_drm(x) container_of(x, struct decon_drm, drm)
#define pipe_to_decon(x) container_of(x, struct decon_drm, pipe)

static const u32 decon_formats[] = {
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_RGBA8888,
	DRM_FORMAT_BGRA8888,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_RGBX8888,
	DRM_FORMAT_BGRX8888,
	DRM_FORMAT_RGB565,
};

/* DECON window pixel format, values from the vendor regs-decon.h. */
static int decon_bppmode(u32 format)
{
	switch (format) {
	case DRM_FORMAT_ARGB8888:
		return 0;
	case DRM_FORMAT_ABGR8888:
		return 1;
	case DRM_FORMAT_RGBA8888:
		return 2;
	case DRM_FORMAT_BGRA8888:
		return 3;
	case DRM_FORMAT_XRGB8888:
		return 4;
	case DRM_FORMAT_XBGR8888:
		return 5;
	case DRM_FORMAT_RGBX8888:
		return 6;
	case DRM_FORMAT_BGRX8888:
		return 7;
	case DRM_FORMAT_RGB565:
		return 8;
	default:
		return -EINVAL;
	}
}

static int decon_connector_get_modes(struct drm_connector *connector)
{
	struct decon_drm *dctx = to_decon_drm(connector->dev);

	return drm_connector_helper_get_modes_fixed(connector, &dctx->mode);
}

static const struct drm_connector_helper_funcs decon_connector_helper_funcs = {
	.get_modes = decon_connector_get_modes,
};

static const struct drm_connector_funcs decon_connector_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static enum drm_mode_status decon_mode_valid(struct drm_simple_display_pipe *pipe,
					     const struct drm_display_mode *mode)
{
	struct decon_drm *dctx = pipe_to_decon(pipe);

	return drm_mode_equal(mode, &dctx->mode) ? MODE_OK : MODE_BAD;
}

/* Program window 0 for a framebuffer.  The window registers are shadowed and
 * latch at the frame start, so this must not run in the middle of a frame. */
static void decon_win_set_fb(struct decon_drm *dctx, u32 format,
			     dma_addr_t addr, u32 whole_x, u32 whole_y)
{
	const struct drm_display_mode *mode = &dctx->mode;
	u32 val;

	val = readl(dctx->regs + SHADOWCON);
	writel(val | SHADOWCON_WIN_PROTECT(0), dctx->regs + SHADOWCON);

	val = readl(dctx->regs + WINCON(0));
	val &= ~WINCON_BPPMODE_MASK;
	val |= WINCON_BPPMODE(decon_bppmode(format));
	writel(val, dctx->regs + WINCON(0));

	writel(0, dctx->regs + VIDOSD_A(0));
	writel(VIDOSD_B_X(mode->hdisplay - 1) | VIDOSD_B_Y(mode->vdisplay - 1),
	       dctx->regs + VIDOSD_B(0));
	/* The hardware derives the line stride from WHOLE_X, so this must
	 * follow the buffer: GBM gives every buffer its own pitch. */
	writel(whole_x, dctx->regs + VIDW_WHOLE_X(0));
	writel(whole_y, dctx->regs + VIDW_WHOLE_Y(0));
	writel(0, dctx->regs + VIDW_OFFSET_X(0));
	writel(0, dctx->regs + VIDW_OFFSET_Y(0));
	writel(addr, dctx->regs + VIDW_ADD0(0));

	val = readl(dctx->regs + SHADOWCON);
	writel(val & ~SHADOWCON_WIN_PROTECT(0), dctx->regs + SHADOWCON);
	writel(DECON_UPDATE_STANDALONE_F, dctx->regs + DECON_UPDATE);
}

static void decon_win_set_fb_of(struct decon_drm *dctx,
				struct drm_framebuffer *fb)
{
	struct drm_gem_dma_object *gem = drm_fb_dma_get_gem_obj(fb, 0);

	if (gem->sgt && gem->vaddr && gem->base.import_attach) {
		struct dma_buf *dmabuf = gem->base.import_attach->dmabuf;

		if (dma_buf_begin_cpu_access(dmabuf, DMA_FROM_DEVICE) == 0) {
			sg_copy_to_buffer(gem->sgt->sgl, gem->sgt->nents,
					  gem->vaddr,
					  min_t(size_t, gem->base.size, dmabuf->size));
			dma_buf_end_cpu_access(dmabuf, DMA_FROM_DEVICE);
		}
	}

	decon_win_set_fb(dctx, fb->format->format,
			 gem->dma_addr + fb->offsets[0],
			 fb->pitches[0] / fb->format->cpp[0], fb->height);
}

static void decon_keep_fb(struct decon_drm *dctx, struct drm_framebuffer *fb)
{
	if (fb == dctx->last_fb || (fb == NULL && dctx->last_fb == NULL))
		return;
	if (fb)
		drm_framebuffer_get(fb);
	if (dctx->last_fb)
		drm_framebuffer_put(dctx->last_fb);
	dctx->last_fb = fb;
}

static void decon_enable(struct drm_simple_display_pipe *pipe,
			 struct drm_crtc_state *crtc_state,
			 struct drm_plane_state *plane_state)
{
	struct decon_drm *dctx = pipe_to_decon(pipe);
	u32 val;

	decon_win_set_fb_of(dctx, plane_state->fb);
	decon_keep_fb(dctx, plane_state->fb);

	val = readl(dctx->regs + WINCON(0));
	writel(val | WINCON_ENWIN, dctx->regs + WINCON(0));

	/* S-Boot left DECON enabled; setting ENVID again is harmless and
	 * restarts scanning if it was stopped. */
	val = readl(dctx->regs + VIDCON0);
	writel(val | VIDCON0_ENVID | VIDCON0_ENVID_F, dctx->regs + VIDCON0);

	writel(DECON_UPDATE_STANDALONE_F, dctx->regs + DECON_UPDATE);

	drm_crtc_vblank_on(&pipe->crtc);
	backlight_enable(dctx->bl);
}

static void decon_disable(struct drm_simple_display_pipe *pipe)
{
	struct decon_drm *dctx = pipe_to_decon(pipe);
	u32 val;

	backlight_disable(dctx->bl);
	drm_crtc_vblank_off(&pipe->crtc);

	val = readl(dctx->regs + VIDINTCON0);
	writel(val & ~(VIDINTCON0_INT_ENABLE | VIDINTCON0_INT_FRAME),
	       dctx->regs + VIDINTCON0);

	val = readl(dctx->regs + WINCON(0));
	writel(val & ~WINCON_ENWIN, dctx->regs + WINCON(0));
	writel(DECON_UPDATE_STANDALONE_F, dctx->regs + DECON_UPDATE);

	/* Leave VIDCON0 alone: DSI keeps streaming and the panel keeps its
	 * timing. */
}

static void decon_update(struct drm_simple_display_pipe *pipe,
			 struct drm_plane_state *old_plane_state)
{
	struct decon_drm *dctx = pipe_to_decon(pipe);
	struct drm_crtc *crtc = &pipe->crtc;
	struct drm_framebuffer *fb = pipe->plane.state->fb;
	struct drm_pending_vblank_event *event = crtc->state->event;

	if (fb)
		decon_win_set_fb_of(dctx, fb);

	if (fb != dctx->last_fb) {
		decon_keep_fb(dctx, fb);
	}

	/* The flip is programmed now, so the picture is at most one frame away;
	 * but the old buffer must not be handed back to userspace before DECON
	 * has actually switched away from it, or it gets overwritten while it
	 * is still on screen.  The event is therefore armed, not sent. */
	if (event) {
		crtc->state->event = NULL;

		spin_lock_irq(&crtc->dev->event_lock);
		if (crtc->state->active && drm_crtc_vblank_get(crtc) == 0)
			drm_crtc_arm_vblank_event(crtc, event);
		else
			drm_crtc_send_vblank_event(crtc, event);
		spin_unlock_irq(&crtc->dev->event_lock);
	}
}

static int decon_enable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct decon_drm *dctx = pipe_to_decon(pipe);
	u32 val;

	writel(VIDINTCON1_INT_FRAME, dctx->regs + VIDINTCON1);
	val = readl(dctx->regs + VIDINTCON0);
	val &= ~VIDINTCON0_FRAMESEL0_MASK;
	writel(val | VIDINTCON0_INT_ENABLE | VIDINTCON0_INT_FRAME |
	       VIDINTCON0_FRAMESEL0_VSYNC, dctx->regs + VIDINTCON0);

	return 0;
}

static void decon_disable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct decon_drm *dctx = pipe_to_decon(pipe);
	u32 val = readl(dctx->regs + VIDINTCON0);

	writel(val & ~(VIDINTCON0_INT_FRAME | VIDINTCON0_INT_ENABLE),
	       dctx->regs + VIDINTCON0);
}

static const struct drm_simple_display_pipe_funcs decon_pipe_funcs = {
	.mode_valid = decon_mode_valid,
	.enable = decon_enable,
	.disable = decon_disable,
	.update = decon_update,
	.enable_vblank = decon_enable_vblank,
	.disable_vblank = decon_disable_vblank,
};

static irqreturn_t decon_irq(int irq, void *data)
{
	struct decon_drm *dctx = data;
	u32 status = readl(dctx->regs + VIDINTCON1);

	if (!(status & VIDINTCON1_INT_FRAME))
		return IRQ_NONE;

	writel(VIDINTCON1_INT_FRAME, dctx->regs + VIDINTCON1);

	drm_crtc_handle_vblank(&dctx->pipe.crtc);

	return IRQ_HANDLED;
}

static const struct drm_mode_config_funcs decon_mode_config_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

DEFINE_DRM_GEM_DMA_FOPS(decon_fops);

static void decon_shadow_gem_free(struct drm_gem_object *obj)
{
	struct drm_gem_dma_object *dma_obj = to_drm_gem_dma_obj(obj);

	if (dma_obj->vaddr)
		dma_free_wc(obj->dev->dev, obj->size, dma_obj->vaddr,
			    dma_obj->dma_addr);
	if (obj->import_attach)
		drm_prime_gem_destroy(obj, dma_obj->sgt);
	drm_gem_object_release(obj);
	kfree(dma_obj);
}

static const struct drm_gem_object_funcs decon_shadow_gem_funcs = {
	.free = decon_shadow_gem_free,
	.print_info = drm_gem_dma_object_print_info,
	.get_sg_table = drm_gem_dma_object_get_sg_table,
	.vmap = drm_gem_dma_object_vmap,
	.mmap = drm_gem_dma_object_mmap,
	.vm_ops = &drm_gem_dma_vm_ops,
};

static struct drm_gem_object *
decon_gem_prime_import_sg_table(struct drm_device *dev,
				struct dma_buf_attachment *attach,
				struct sg_table *sgt)
{
	struct drm_gem_dma_object *dma_obj;
	struct drm_gem_object *obj;

	obj = drm_gem_dma_prime_import_sg_table(dev, attach, sgt);
	if (!IS_ERR(obj))
		return obj;

	/* Fallback for non-contiguous dma-bufs (e.g. Panfrost shmem):
	 * allocate a contiguous CMA shadow buffer and copy on frame update. */
	dma_obj = drm_gem_dma_create(dev, attach->dmabuf->size);
	if (IS_ERR(dma_obj)) {
		dev_err_ratelimited(dev->dev,
			"shadow CMA alloc failed (%ld): size=%zu\n",
			PTR_ERR(dma_obj), attach->dmabuf->size);
		return ERR_CAST(dma_obj);
	}

	dma_obj->sgt = sgt;
	dma_obj->base.funcs = &decon_shadow_gem_funcs;
	return &dma_obj->base;
}

static const struct drm_driver decon_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.name = "exynos7570-decon",
	.desc = "Exynos 7570 DECON",
	.date = "20261205",
	.major = 1,
	.minor = 0,
	.patchlevel = 0,
	.fops = &decon_fops,
	DRM_GEM_DMA_DRIVER_OPS_WITH_DUMB_CREATE(drm_gem_dma_dumb_create),
	.gem_prime_import_sg_table = decon_gem_prime_import_sg_table,
};

static int decon_probe(struct platform_device *pdev)
{
	struct decon_drm *dctx;
	struct device *dev = &pdev->dev;
	struct display_timings *timings;
	struct videomode vm;
	int irq, ret;
	u32 val;

	dctx = devm_drm_dev_alloc(dev, &decon_driver, struct decon_drm, drm);
	if (IS_ERR(dctx))
		return PTR_ERR(dctx);

	dctx->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(dctx->regs))
		return PTR_ERR(dctx->regs);

	dctx->bl = devm_of_find_backlight(dev);
	if (IS_ERR(dctx->bl))
		return dev_err_probe(dev, PTR_ERR(dctx->bl), "failed to find backlight\n");

	timings = of_get_display_timings(dev->of_node);
	if (!timings)
		return dev_err_probe(dev, -EINVAL, "no display-timings\n");

	ret = videomode_from_timings(timings, &vm, 0);
	if (ret)
		return ret;
	drm_display_mode_from_videomode(&vm, &dctx->mode);
	dctx->mode.type |= DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;

	ret = drmm_mode_config_init(&dctx->drm);
	if (ret)
		return ret;

	dctx->drm.mode_config.min_width = dctx->mode.hdisplay;
	dctx->drm.mode_config.max_width = dctx->mode.hdisplay;
	dctx->drm.mode_config.min_height = dctx->mode.vdisplay;
	dctx->drm.mode_config.max_height = dctx->mode.vdisplay;
	dctx->drm.mode_config.funcs = &decon_mode_config_funcs;
	dctx->drm.mode_config.preferred_depth = 32;

	ret = drm_connector_init(&dctx->drm, &dctx->connector,
				 &decon_connector_funcs, DRM_MODE_CONNECTOR_VIRTUAL);
	if (ret)
		return ret;
	drm_connector_helper_add(&dctx->connector, &decon_connector_helper_funcs);

	ret = drm_simple_display_pipe_init(&dctx->drm, &dctx->pipe,
					   &decon_pipe_funcs, decon_formats,
					   ARRAY_SIZE(decon_formats), NULL,
					   &dctx->connector);
	if (ret)
		return ret;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	/* S-Boot may have left a frame interrupt pending; mask and clear it
	 * before installing our handler. */
	val = readl(dctx->regs + VIDINTCON0);
	writel(val & ~(VIDINTCON0_INT_ENABLE | VIDINTCON0_INT_FRAME),
	       dctx->regs + VIDINTCON0);
	writel(VIDINTCON1_INT_FRAME, dctx->regs + VIDINTCON1);

	ret = devm_request_irq(dev, irq, decon_irq, 0, dev_name(dev), dctx);
	if (ret)
		return ret;

	if (dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32)))
		return -ENODEV;

	drm_mode_config_reset(&dctx->drm);

	ret = drm_vblank_init(&dctx->drm, dctx->drm.mode_config.num_crtc);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, &dctx->drm);

	ret = drm_dev_register(&dctx->drm, 0);
	if (ret)
		return ret;

	drm_fbdev_dma_setup(&dctx->drm, 32);

	return 0;
}

static void decon_remove(struct platform_device *pdev)
{
	struct drm_device *drm = platform_get_drvdata(pdev);
	struct decon_drm *dctx = to_decon_drm(drm);

	drm_dev_unregister(drm);
	drm_atomic_helper_shutdown(drm);
	decon_keep_fb(dctx, NULL);
}

static const struct of_device_id decon_of_match[] = {
	{ .compatible = "samsung,exynos7570-decon" },
	{ }
};
MODULE_DEVICE_TABLE(of, decon_of_match);

static struct platform_driver decon_platform_driver = {
	.probe = decon_probe,
	.remove_new = decon_remove,
	.driver = {
		.name = "exynos7570-decon",
		.of_match_table = decon_of_match,
	},
};

drm_module_platform_driver(decon_platform_driver);

MODULE_DESCRIPTION("Exynos 7570 DECON DRM driver");
MODULE_LICENSE("GPL");
