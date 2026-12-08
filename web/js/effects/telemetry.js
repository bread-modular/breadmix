// Payloads of the existing selected-slot `insert_meter` wire format. The host
// validates stream identity, ordering and lifetime independently of the payload.
export const levels = Object.freeze({
  history: true,
  decode: (m) => ({ input: m.input_db, output: m.output_db }),
});

const reduction = (v) => Number.isFinite(v) && v >= 0;
const decodeDynamics = (m) => Number.isFinite(m.detector_db) && reduction(m.gr_db) ?
  { ...levels.decode(m), detector: m.detector_db, gr: m.gr_db } : null;

export const dynamics = Object.freeze({ history: true, decode: decodeDynamics });
export const bandDynamics = Object.freeze({
  history: true,
  decode(m) {
    const sample = decodeDynamics(m);
    return sample && [m.gr_lo, m.gr_mid, m.gr_hi].every(reduction) ?
      { ...sample, gr_lo: m.gr_lo, gr_mid: m.gr_mid, gr_hi: m.gr_hi } : null;
  },
});
