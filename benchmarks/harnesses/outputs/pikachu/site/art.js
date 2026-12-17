// A small pixel grid, rendered as one scalable SVG. Draw distant layers first.
export function landscape() {
  const w = 224, h = 84;
  const pixels = Array.from({ length: h }, (_, y) =>
    Array(w).fill(["#ffd324", "#ffdc39", "#ffe451", "#ffeb74", "#fff19a"][Math.min(4, y >> 3)]));
  let seed = 142;
  const rand = () => (seed = seed * 16807 % 2147483647) / 2147483647;
  function rect(x, y, width, height, color) {
    for (let i = y; i < y + height; i++)
      pixels[i]?.fill(color, Math.max(0, x), Math.max(0, x + width));
  }
  for (let i = 0; i < 65; i++) {
    const x = Math.floor(rand() * w), y = Math.floor(rand() * 39);
    rect(x, y, 2 + Math.floor(15 * rand()), 1, "#ffe660");
  }
  for (let i = -14; i <= 14; i++) {
    const r = Math.round(Math.sqrt(204 - i*i));
    rect(90-r, 31+i, r*2, 1, "#fffefa");
  }
  for (const [x,y,n] of [[1,19,39],[42,25,19],[126,16,32],[163,11,20],[192,24,36],[67,35,14],[101,31,15]]) {
    for (let i = 0; i < 10; i++) {
      const offset = Math.floor(rand()*n*.8);
      const height = Math.floor(rand()*n*.16)+1;
      rect(x+offset,y-height, Math.floor(n*.24),height,"#fff8ce");
    }
    rect(x-4,y,n+6,1,"#fff8ce");
  }
  const ink = "#191a18";
  for (const [x,y] of [[113,21],[122,24],[118,17]]) {
    rect(x,y,1,1,ink);
    rect(x-2,y-1,2,1,ink);
    rect(x+1,y-1,2,1,ink);
  }
  function ridge(points, color, roughness, trees = 0) {
    let i = 1, noise = 0;
    for (let x = 0; x < w; x++) {
      if (x > points[i][0]) i++;
      const [a,b] = points[i-1], [c,d] = points[i];
      noise = noise*.72 + (rand()-.5)*roughness;
      const y = Math.round(b+(d-b)*(x-a)/(c-a)+noise);
      rect(x,y,1,h,color);
      if (trees && rand() < .32) pine(x,y+1,Math.floor(rand()*trees)+2,color);
    }
  }
  function pine(x,y,n,color) {
    rect(x,y-n,1,n,color);
    for (let i = 2; i < n*.9; i++) {
      const r = Math.floor(i*.20*(1-(i%5)*.12)+rand()*.9);
      rect(x-r,y-n+i,2*r+1,1,color);
    }
  }
  ridge([[0,34],[12,38],[25,30],[44,43],[55,39],[80,51],[99,42],[104,44],[132,32],[147,41],[173,28],[194,40],[224,29]],"#f5bf32",3);
  ridge([[0,26],[34,49],[51,46],[94,59],[127,47],[137,50],[165,40],[187,49],[224,36]],"#dc9427",2,3);
  ridge([[0,44],[24,40],[49,54],[79,62],[92,66],[130,55],[173,57],[224,30]],"#a26526",2,5);
  ridge([[0,36],[35,57],[49,58],[87,75],[118,68],[162,54],[183,58],[224,41]],"#604121",2,8);
  ridge([[0,55],[30,66],[60,77],[95,89],[120,78],[134,68],[146,66],[170,65],[185,60],[224,50]],ink,2);
  for (const [x,y,n] of [[1,69,58],[9,65,42],[20,70,52],[28,72,29],[36,75,33],[43,79,23],[50,81,16],[59,82,12],[184,67,17],[193,67,33],[200,61,26],[210,62,49],[222,62,58]]) pine(x,y,n,ink);
  // Hiker with a windblown scarf.
  const figure = [
    "           ####  ","          ###### ","         ########","         ########",
    "         #+######","          +##### ","  ##    +++++++  ","#+++##+++####### ",
    "     ++  #######+","         #####.##","        ######.##","        ######.##",
    "        ######.##","         ####### ","         ######  ","         ### ##  ",
    "         ##  ##  ","        ###  ### ","        ###  ### "
  ];
  rect(138,65,24,3,ink);
  figure.forEach((line,y) => [...line].forEach((p,x) => {
    if (p !== " ") rect(137+x,47+y,1,1,p === "+" ? "#ffda24" : p === "." ? "#73522c" : ink);
  }));
  const layers = new Map();
  pixels.forEach((row,y) => {
    for (let x=0; x<w;) {
      const color = row[x], start = x;
      while (row[x] === color) x++;
      layers.set(color,(layers.get(color) ?? "")+`M${start} ${y}h${x-start}v1H${start}z`);
    }
  });
  return `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 ${w} ${h}" shape-rendering="crispEdges">${
    Array.from(layers,([c,d])=>`<path fill="${c}" d="${d}"/>`).join("")
  }</svg>`;
}
