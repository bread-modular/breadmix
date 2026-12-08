import { contourView } from "../contour.js";
import { find } from "../fx.js";

const valid = (a) => Array.isArray(a) && (a.length === 80 || a.length === 384) && a.every(Number.isFinite);

export const contourUi = {
  type: "contour",
  about: "Five-band graphic EQ with a live spectrum and frequency audition",
  glyph: "M2 15C9 15 10 4 16 4S24 21 30 21S36 11 46 11",
  mount: contourView,
  summary: (desc, at, text) => `${desc.params.filter((p) => p.id.endsWith("_type") && at(p) > 0).length} / 5 bands · ${text(find(desc, "listen"))}`,
  telemetry: {
    history: false,
    decode: (m) => ({ pre: valid(m.pre_db) ? m.pre_db : null,
      post: valid(m.post_db) && m.post_db.length === m.pre_db?.length ? m.post_db : null }),
  },
};
