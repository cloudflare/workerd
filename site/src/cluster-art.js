// The cluster drawn with one unit, the Durable Object: a cube in the hero, a
// square in the scale diagram, the tiles of the mark. Filled in the three
// oranges is running on a workerd instance; an ink outline alone is
// hibernated, or asleep in the bucket.
// Styles: landing.css.

// Both drawings sit on their panel's dot grid (landing.css .dot-grid: a dot every 16 units at 8 + 16k), drawn in
// panel units: one drawing unit is one --du on the page (--col / 122 above 1023px), and each SVG's viewBox starts on a
// multiple of 16, so every point at 8 + 16k lands on a dot at any width. Plane corners, link ends and label lines
// are all on dots (DOT_POINTS, as data-dot-points; npm run check:grid measures them at every width). The planes are 2:1 isometric so their
// corners can sit on a square grid.
export const HERO_VIEW = [16, 160, 576, 416];

// Three faces, each its own unstroked path so each takes its own orange (landing.css): top light, left medium, right
// dark, in one group that fades as the object sleeps and wakes. Then one outline with every edge drawn once: stroking
// each face would draw the shared edges twice, heavier than the 1px plane and link lines.
const CUBE = '<g class="schematic-faces"><path class="schematic-cell-left" d="M-14 0 0 7v14l-14-7Z"/><path class="schematic-cell-right" d="M0 7 14 0v14L0 21Z"/><path class="schematic-cell-top" d="M0-7 14 0 0 7-14 0Z"/></g><path class="schematic-cube-edge" d="M0-7 14 0v14L0 21-14 14V0ZM-14 0 0 7 14 0M0 7v14"/>';
// Each instance slot k loops on its own period (30–42s) and phase, so no two change together (landing.css
// @keyframes hero-cube and hero-faces). A bucket cube that shares a slot's loop holds that slot's object while it is
// evicted (hero-stored), so the object visibly moves down to the bucket and back up when it wakes.
const loop = k => { const p = 30 + k * 5 % 13; return ` style="--p:${p}s;--d:${-(k * .618 % 1 * p).toFixed(1)}s"`; };
// A cube by the centre of its base (14 below the top face's centre).
const cube = ([x, y, state], zone, k) => `<g transform="translate(${x} ${y - 14})" data-cube-zone="${zone}" aria-hidden="true"><g class="schematic-cube" data-state="${state}"${k === undefined ? '' : loop(k)}>${CUBE}</g></g>`;
// Four slots on an instance, by base centre from the plane's centre: back, right, left, front.
const SLOTS = [[0, -16], [32, 0], [-32, 0], [0, 16]];
const diamond = (cx, cy, hw, hh) => [[cx, cy - hh], [cx + hw, cy], [cx, cy + hh], [cx - hw, cy]];
const pathOf = points => `M${points.map(p => p.join(' ')).join('L')}Z`;
// Instances (half 96 × 48) and the bucket (half 256 × 128) are flat planes, no slab sides.
const DECKS = [[296, 232], [168, 328], [424, 328]];
const BUCKET = diamond(296, 424, 256, 128);
const deck = ([cx, cy], zone, states) => `<path class="schematic-base" d="${pathOf(diamond(cx, cy, 96, 48))}"/>` +
  states.map((st, k) => cube([cx + SLOTS[k][0], cy + SLOTS[k][1], st], zone, (zone - 1) * 4 + k)).join('');
// A dotted link drawn as separate dashes (3 long, gaps near 4), so a dash sits exactly on each end at any size; a
// stroke-dasharray would be in screen px under non-scaling strokes and end anywhere in its pattern.
const dotted = ([x1, y1, x2, y2]) => {
  const length = Math.hypot(x2 - x1, y2 - y1), gaps = Math.max(1, Math.round((length - 3) / 7));
  const step = (length - 3) / gaps, ux = (x2 - x1) / length, uy = (y2 - y1) / length, n = v => +v.toFixed(2);
  return Array.from({ length: gaps + 1 }, (_, i) => `M${n(x1 + ux * i * step)} ${n(y1 + uy * i * step)}l${n(ux * 3)} ${n(uy * 3)}`).join('');
};
// Links between planes, each from the plane above to the plane below: the top instance's lower edges to the side
// instances' upper edges, and each instance's front corner down onto the bucket.
const CONNECTIONS = [[264, 264, 200, 296], [328, 264, 392, 296]];
const STORAGE_LINKS = [[296, 280, 296, 392], [168, 376, 168, 440], [424, 376, 424, 440]];
// Label lines: from a plane corner, a first leg that carries on one of the plane's edges at the same 2:1 angle,
// then horizontal, with the label on the line's height past its end. Each is [corner, bend, end]. The labels line
// up with the bucket's outer points: workerd instances ends at its right point (552), Object store bucket starts at
// its left point (40).
const LEADERS = [[[296, 184], [328, 168], [392, 168]], [[296, 552], [264, 568], [216, 568]]];
// Bucket cubes: one under each instance shares the loop of one of its slots (the fourth number); the rest stay put.
const STORED = [[264, 496, 'solid'], [296, 512, 'solid', 3], [328, 496, 'solid'], [136, 440, 'ghost', 6], [232, 456, 'ghost'], [360, 448, 'ghost'], [456, 448, 'ghost', 9]];
export const DOT_POINTS = {
  hero: [...DECKS.flatMap(([x, y]) => diamond(x, y, 96, 48)), ...BUCKET,
    ...[...CONNECTIONS, ...STORAGE_LINKS].flatMap(([x1, y1, x2, y2]) => [[x1, y1], [x2, y2]]), ...LEADERS.flat()],
};

// Three instances over one bucket. As drawn, the still; in motion, objects on the instances run, sleep, wake and
// are evicted, and new ones arrive (cube, loop).
export function heroCluster() {
  // The hero is inline SVG, so the page's @font-face (tokens.css) reaches it; the attribute names Paper Mono on the
  // drawing itself, so the labels never depend on a page rule to pick it.
  return `<svg viewBox="${HERO_VIEW.join(' ')}" role="img" aria-labelledby="hero-schematic-title" data-dot-points="${DOT_POINTS.hero.join(' ')}" font-family="'Paper Mono', ui-monospace, monospace">
    <title id="hero-schematic-title">Three workerd instances running Durable Objects above one shared object store bucket. Objects on the instances run, sleep and wake, and those not running sleep in the bucket.</title>
    <path class="schematic-backing" d="${pathOf(BUCKET)}"/>
    ${STORED.map(([x, y, state, k]) => cube([x, y, state], 'storage', k)).join('')}
    <path class="schematic-storage-links" d="${STORAGE_LINKS.map(dotted).join('')}"/>
    <path class="schematic-connections" d="${CONNECTIONS.map(dotted).join('')}"/>
    ${deck(DECKS[0], '01', ['solid', 'solid', 'solid', 'ghost'])}
    ${deck(DECKS[1], '02', ['solid', 'ghost', 'ghost', 'solid'])}
    ${deck(DECKS[2], '03', ['solid', 'solid', 'empty', 'solid'])}
    ${LEADERS.map(points => `<path class="schematic-leader" d="M${points.map(p => p.join(' ')).join('L')}"/>`).join('')}
    <text class="schematic-label" x="552" y="168" text-anchor="end">workerd instances</text>
    <text class="schematic-label" x="40" y="568">Object store bucket</text>
  </svg>`;
}

// Your infrastructure: three instances exchange frames with one bucket, and each takes requests from outside. In
// panel units on the dot grid like the hero (SCALE_VIEW starts on a multiple of 16): box corners and wire ends sit
// on dots. Object squares are 6 on an 8 pitch. Every label is sentence case, Paper Mono and one size (12, the brand
// label size), with its baseline on the 8 grid.
export const SCALE_VIEW = [32, 48, 688, 544];
const BUCKET_BOX = [40, 104, 256, 480];
// Each VM's top and height: only the first has room for a caption. The column
// sits centered on the bucket, 48 between boxes.
const VMS = [[168, 96], [312, 80], [440, 80]];
const VM_BOX = ([y, h]) => [360, y, 256, h];
const WIRES = VMS.flatMap(([y]) => [[296, y + 48, 360, y + 48],
  [712, y + 32, 616, y + 32], [616, y + 64, 712, y + 64]]);
const corners = ([x, y, w, h]) => [[x, y], [x + w, y], [x + w, y + h], [x, y + h]];
DOT_POINTS.scale = [...corners(BUCKET_BOX), ...VMS.flatMap(v => corners(VM_BOX(v))), ...WIRES.flatMap(([x1, y1, x2, y2]) => [[x1, y1], [x2, y2]])];
export function scaleCluster() {
  const box = ([x, y, w, h]) => `<rect class="ca-box" x="${x}" y="${y}" width="${w}" height="${h}"/>`;
  const grid = (x, y, cols, rows, id) => `<rect fill="url(#${id})" x="${x}" y="${y}" width="${cols * 8}" height="${rows * 8}"/>`;
  // n running objects packed from the left, column by column, so each VM's
  // load reads as a length: the first hot fraction dark, up to warm medium,
  // the rest nearly idle (light). The busiest VM has the most hot objects.
  const dots = (x, y, rows, n, hot, warm) => Array.from({ length: n }, (_, k) =>
    `<rect class="ca-dot ca-dot-${k < n * hot ? 'dark' : k < n * warm ?
      'medium' : 'light'}" x="${x + Math.floor(k / rows) * 8 + 1}" ` +
    `y="${y + k % rows * 8 + 1}" width="6" height="6"/>`).join('');
  const wire = ([x1, y1, x2, y2], arrow) => `<path class="ca-wire" d="M${x1} ${y1}H${x2}"${arrow ? ' marker-end="url(#ca-arrow)"' : ''}/>`;
  const vm = ([y, h], i, ...load) => `${box(VM_BOX([y, h]))}
    <text class="ca-label" x="376" y="${y + 24}">workerd on its own VM</text>
    ${dots(376, y + 32, 3, ...load)}
    ${WIRES.slice(i * 3, i * 3 + 3).map((w, k) => wire(w, k > 0)).join('')}`;
  return `<svg viewBox="${SCALE_VIEW.join(' ')}" aria-hidden="true" data-dot-points="${DOT_POINTS.scale.join(' ')}" font-family="'Paper Mono', ui-monospace, monospace">
    <defs>
      <pattern id="ca-off" width="8" height="8" patternUnits="userSpaceOnUse" x="56" y="152"><rect class="ca-dot-idle" x="1" y="1" width="6" height="6"/></pattern>
      <marker id="ca-arrow" markerWidth="7" markerHeight="7" refX="6" refY="3" orient="auto-start-reverse" markerUnits="userSpaceOnUse"><path class="ca-head" d="M0 0 6 3 0 6Z"/></marker>
    </defs>
    <text class="ca-label" x="40" y="72">Your infrastructure</text>
    ${box(BUCKET_BOX)}
    <text class="ca-label" x="168" y="136" text-anchor="middle">Object store bucket</text>
    ${grid(56, 152, 28, 47, 'ca-off')}
    <text class="ca-label ca-note" x="168" y="552" text-anchor="middle">SQLite WALs and snapshots</text>
    <text class="ca-label ca-note" x="168" y="568" text-anchor="middle">10,000s of inactive objects</text>
    ${vm(VMS[0], 0, 46, 0.15, 0.45)}${vm(VMS[1], 1, 19, 0.05, 0.25)}
    ${vm(VMS[2], 2, 31, 0.1, 0.35)}
    <text class="ca-label ca-note" x="376" y="248">One SQLite database per object</text>
    <text class="ca-label ca-note" x="664" y="192" text-anchor="middle">Requests</text>
    <text class="ca-label ca-note" x="664" y="256" text-anchor="middle">Responses</text>
  </svg>`;
}
