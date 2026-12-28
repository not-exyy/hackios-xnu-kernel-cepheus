/* Host-only geometry checks for the SpringBoard icon zoom. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../userland/userland/src/cepheus_app_close_shape.h"

static void
expect_stock(struct cepheus_zoom_radii stock, double scale, double layout_scale, double radius)
{
	struct cepheus_zoom_radii result = cepheus_close_shape(stock, scale, layout_scale, radius);
	assert(memcmp(&stock, &result, sizeof(stock)) == 0);
}

int
main(void)
{
	const double layout = 60.0 / 414;
	struct cepheus_zoom_radii circle = { 207, 207, 207, 207 };
	struct cepheus_zoom_radii rounded = cepheus_close_shape(circle, 1, layout, 13.5);

	assert(fabs(rounded.a - 93.15) < 1e-10);
	assert(rounded.b == rounded.a && rounded.c == rounded.a && rounded.d == rounded.a);
	struct cepheus_zoom_radii scaled = { 155.25, 155.25, 155.25, 155.25 };
	rounded = cepheus_close_shape(scaled, 0.75, layout, 13.5);
	assert(rounded.a == (13.5 / layout * 0.75));
	assert(cepheus_close_shape(scaled, 0.75, 0.125, 13.5).a == 81.0);
	expect_stock(rounded, 0.75, layout, 13.5);
	expect_stock((struct cepheus_zoom_radii){ 207, 207, 206, 207 }, 1, layout, 13.5);
	expect_stock((struct cepheus_zoom_radii){ 0 }, 1, layout, 13.5);
	expect_stock(circle, 0, layout, 13.5);
	expect_stock(circle, 1, 0, 13.5);
	expect_stock(circle, 1, layout, 0);
	expect_stock(circle, 1, layout, 31);
	expect_stock(circle, 1, layout, NAN);
	expect_stock(circle, 1, INFINITY, 13.5);
	/* Measured on 24B156 with a 64-point icon on the 414-point display. */
	assert(fabs(cepheus_close_shape(circle, 1, 64.0 / 414, 16.64).a - 107.64) < 1e-10);
	struct cepheus_zoom_radii app = { 41.5, 41.5, 40, 0 };
	struct cepheus_zoom_radii opening = cepheus_open_shape(circle, app);
	assert(memcmp(&opening, &app, sizeof(app)) == 0);
	assert(cepheus_open_shape(app, circle).a == app.a);
	assert(cepheus_open_shape(circle, (struct cepheus_zoom_radii){ 0 }).a == 0);
	assert(cepheus_open_shape(circle, (struct cepheus_zoom_radii){ 40, NAN, 40, 40 }).a == circle.a);
	assert(cepheus_open_shape(circle, (struct cepheus_zoom_radii){ 40, 210, 40, 40 }).a == circle.a);
	puts("cepheus_app_close_shape: ok (open and close)");
	return 0;
}
