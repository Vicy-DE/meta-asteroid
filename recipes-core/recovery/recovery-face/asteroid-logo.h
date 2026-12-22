/*
 * The AsteroidOS logo: squares standing on a corner, each with its colour.
 *
 * Source: icons/asteroid/logo-asteroidos-color.svg of asteroid-icons-ion
 * (https://github.com/AsteroidOS/asteroid-icons-ion), MIT license; the same
 * file is watchfaces-img/asteroid-logo.svg of asteroid-launcher (BSD).
 * Positions and colours are taken from the SVG as they are.
 *
 * SPDX-License-Identifier: MIT
 */

#define LOGO_SIZE 2000  /* width and height of the picture */
#define LOGO_HALF 200   /* centre of a square to its corners */

static const struct {
    short x, y; /* centre, y pointing down */
    unsigned char rgb[3];
} logo[] = {
    { 1000, 200, { 0xbe, 0x37, 0x29 } },
    { 1200, 400, { 0xdc, 0x29, 0x19 } },
    { 1400, 600, { 0xe5, 0x4b, 0x3a } },
    { 1600, 800, { 0xe5, 0x69, 0x34 } },
    { 1800, 1000, { 0xe5, 0x7c, 0x21 } },
    { 800, 400, { 0xdc, 0x29, 0x19 } },
    { 1000, 600, { 0xe5, 0x4b, 0x3a } },
    { 1600, 1200, { 0xe5, 0x8a, 0x21 } },
    { 600, 600, { 0xe5, 0x4b, 0x3a } },
    { 1000, 1000, { 0xe5, 0x7c, 0x21 } },
    { 1400, 1400, { 0xf1, 0x9a, 0x11 } },
    { 400, 800, { 0xe5, 0x69, 0x34 } },
    { 600, 1000, { 0xe5, 0x7c, 0x21 } },
    { 800, 1200, { 0xe5, 0x8a, 0x21 } },
    { 1200, 1600, { 0xf0, 0xae, 0x0e } },
    { 200, 1000, { 0xe5, 0x7c, 0x21 } },
    { 400, 1200, { 0xe5, 0x8a, 0x21 } },
    { 600, 1400, { 0xf1, 0x9a, 0x11 } },
    { 800, 1600, { 0xf0, 0xae, 0x0e } },
    { 1000, 1800, { 0xf0, 0xc3, 0x0e } },
};
