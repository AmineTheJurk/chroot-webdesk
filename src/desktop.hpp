// --launch, --stop, --status, --gpu-test.
#pragma once

namespace wd {
void launch(int width, int height, int port);
void stop();
void status();
int gpuTest();
}
