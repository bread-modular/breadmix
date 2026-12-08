// Optional UI modules, keyed by their wire type. This does not control the
// chooser: hello.fx advertises installed DSP modules and their parameter order.
import { createFxUi } from "./fx-ui.js";
import { compressorUi } from "./effects/compressor.js";
import { contourUi } from "./effects/contour-ui.js";
import { filterUi } from "./effects/filter.js";
import { glueUi } from "./effects/glue.js";
import { limiterUi } from "./effects/limiter.js";
import { multibandUi } from "./effects/multiband.js";
import { delayverbUi, resonatorUi } from "./effects/rack.js";

export const builtInFxUi = createFxUi([
  filterUi, limiterUi, multibandUi, compressorUi, glueUi, delayverbUi, resonatorUi, contourUi,
]);
