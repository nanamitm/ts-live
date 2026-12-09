#pragma once

extern "C" {
#include <libavutil/frame.h>
}

void initWebGpu();
void resetWebGpu();
void resizeSwapChain(int width, int height);
void drawWebGpu(AVFrame *frame, bool renderFlag, bool deinterlaceFlag,
                bool bwdifFlag);
