// The production executable currently owns stb_image_write's implementation
// in osgb23dtile.cpp.  The focused mesh-processor test does not link that large
// translation unit, so it supplies the same one-definition implementation here.
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
