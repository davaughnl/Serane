// Draw in a low-resolution grid; use an integer pixel scale for the skyline.
export function valley(canvas) {
  const ctx = canvas.getContext("2d");
  const w = canvas.width = Math.round(canvas.clientWidth * 103 / canvas.clientHeight);
  const h = canvas.height = 103;
  let seed = 982;
  const random = () => (seed = seed * 16807 % 2147483647) / 2147483647;
  function rect(x, y, width, height, color) {
    ctx.fillStyle = color;
    ctx.fillRect(Math.floor(x), Math.floor(y), Math.ceil(width), Math.ceil(height));
  }
  const sun = Math.floor(w * .48);
  for (let i = -23; i <= 23; i++) {
    const r = Math.round(Math.sqrt(23 ** 2 - i ** 2));
    if (![5, 11, 16].includes(i)) rect(sun - r, 55+i, r*2, 1, "#ffcf39");
  }
  for (let i = 0; i < 19; i++) {
    const x = random()*w, y = 23 + random()*39;
    for (let j = 0; j < 6; j++)
      rect(x+random()*24, y+random()*4, 4+random()*21, 1+random()*1.5, "#ffe69a");
  }
  for (const [x, y] of [[-40,35],[-33,30],[-29,38],[31,46],[40,42]]) {
    for (const i of [-2,-1,0,1,2]) rect(sun+x+i,y+(i===0?1:0),1,1,"#7d5d27");
  }
  function pine(x, y, size, color) {
    const top = y - size;
    rect(x, top, size>31?2:1, size+1, color);
    for (let j = 2; j < size*.9; j++) {
      const width = Math.floor((.4 + (j%6)/9 + random()*.35)*j*.24);
      rect(x-width, top+j, width*2+1, 1, color);
      if (width>2) rect(x-width-1,top+j+1,2,1,color);
    }
  }
  // A turbulent ridge around each hand placed peak.
  function ridge(points, color, shade, trees = 0) {
    let jitter = 0, segment = 1;
    for (let x = 0; x<w; x++) {
      const t = x/w;
      if (t > points[segment][0]) segment++;
      const [a,b] = points[segment-1], [c,d] = points[segment];
      jitter = jitter*.86 + (random()-.5)*2;
      const y = Math.floor(b+(d-b)*(t-a)/(c-a)+jitter);
      rect(x,y,1,h,color);
      if (shade && b<d) rect(x,y,1,2+random()*6+(d-b)*.28,shade);
      if (trees && random()<.6) pine(x,y+2,2+random()*trees,color);
    }
  }
  ridge([[0,33],[.1,53],[.19,38],[.25,55],[.33,42],[.46,67],[.55,62],[.62,51],[.66,57],[.74,36],[.83,58],[.94,32],[1,42]],"#ffdc76","#ffd35b");
  ridge([[0,58],[.08,45],[.18,65],[.26,52],[.44,76],[.5,68],[.56,72],[.72,56],[.8,62],[.93,42],[1,56]],"#efb537","#e9a732",3);
  ridge([[0,47],[.16,73],[.21,67],[.47,85],[.63,76],[.7,68],[.76,71],[1,45]],"#bd7724",null,6);
  ridge([[0,58],[.11,74],[.18,79],[.29,75],[.5,95],[.61,88],[.72,78],[.8,72],[.86,74],[1,51]],"#754619",null,9);
  const ink = "#25221b";
  ridge([[0,65],[.12,84],[.25,91],[.46,102],[.65,95],[.8,84],[.9,82],[1,67]],ink,null,6);
  for (let i=0;i<60;i++) {
    const edge = random()**2;
    const x = Math.round(edge*w*.43);
    pine(random()<.5 ? x : w-x, 84+edge*22, 8+(1-edge)*random()*47,ink);
  }
  // A cabin on the near ridge.
  const x = Math.floor(.76*w);
  rect(x,76,16,17,ink);
  rect(x+11,68,2,7,ink);
  for(let i=0;i<8;i++) rect(x+5-i,69+i,6+i*2,1,ink);
  for(const dx of [2,5,11]) rect(x+dx,78,2,3,"#ffda48");
  for(let i=0;i<9;i++) rect(x+11+Math.floor(i*.7),65-i*2,2+i/3,1,"#fff1b5");
}
