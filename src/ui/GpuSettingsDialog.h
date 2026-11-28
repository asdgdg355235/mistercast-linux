#pragma once

#include "gpu/GpuVideo.h"

class QWidget;
class QString;

namespace mistercast {
GpuVideoOptions loadGpuOptions();
void showGpuSettings(QWidget* parent, GpuVideoOptions& options, const QString& status);
}
