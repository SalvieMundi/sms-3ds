#include <stdio.h>
#include <stdlib.h>
#include <JSystem/J3D/J3DGraphBase/J3DShape.hpp>
#include <JSystem/J3D/J3DGraphBase/J3DDrawBuffer.hpp>
void J3DShape::draw() const { fprintf(stderr, "j3d stub reached: J3DShape::draw\n"); abort(); }
J3DDrawBuffer::sortFunc J3DDrawBuffer::sortFuncTable[6];

