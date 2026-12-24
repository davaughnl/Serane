// A deterministic low-resolution landscape. Keep the lookout on the right as the viewport changes.
function landscape(canvas) {
  const c = canvas.getContext('2d')
  const w = canvas.width = Math.round(canvas.clientWidth / 2.35)
  const h = canvas.height = Math.round(canvas.clientHeight / 2.35)
  const small = canvas.clientWidth < 760
  const scale = Math.min(w / 365, h / 225)
  let seed = 197
  const rand = () => (seed = seed * 16807 % 2147483647) / 2147483647
  const box = (x,y,width,height,color) => {
    c.fillStyle = color
    c.fillRect(Math.round(x),Math.round(y),Math.ceil(width),Math.ceil(height))
  }
  function line(x,y,X,Y,color,size=1) {
    const n = Math.max(Math.abs(X-x), Math.abs(Y-y))
    for (let i=0;i<=n;i++) box(x+(X-x)*i/n,y+(Y-y)*i/n,size,size,color)
  }
  const sky = c.createLinearGradient(0,h*.2,0,h)
  ;['#fffcf3','#fff4cd','#ffdc77','#ffa641'].forEach((color,i)=>sky.addColorStop(i/3,color))
  box(0,0,w,h,sky)
  const sx = w*(small ? .43 : .67), sy = h*(small ? .445 : .417)
  const r = Math.min(w*(small ? .145 : .114),small ? 32 : 51*scale)
  for (let i=-Math.floor(r);i<=r;i++) {
    const d = Math.sqrt(r*r-i*i)
    box(sx-d,sy+i,2*d,1,i>r*.4?'#ffb51f':'#ffcc26')
  }
  for(let i=0;i<49;i++){
    const x=rand()*w,y=h*(.12+rand()*.55)
    const color = i%3?'#fffdf3':'#ffeab0'
    for(let j=0;j<7;j++) box(x+rand()*45,y+Math.floor(rand()*4)*2,rand()*51+4,1+rand()*2,color)
  }
  const ink='#211e19', tx=Math.floor(w*(small ? .77 : .795)), ty=Math.floor(h*.685)
  function pine(x,y,height,color) {
    box(x,y-height,1,height+2,color)
    for(let j=2;j<height*.92;j++){
      const b=Math.round(j*(.12+.14*rand()))
      box(x-b,y-height+j,b*2+1,1,color)
    }
  }
  function ridge(level,amplitude,color,treeHeight,phase) {
    let noise=0
    for(let x=0;x<w;x++){
      noise=noise*.93+(rand()-.5)*2.5
      const y = h*level + amplitude*scale*(Math.sin(x*.036+phase)+.5*Math.cos(x*.069)+.24*Math.sin(x*.124+phase))+noise
      box(x,y,1,h,color)
      if(treeHeight && rand()<.48) pine(x,y+2,rand()*treeHeight*scale+3,color)
    }
  }
  ridge(.565,13,'#ffdc79',0,2)
  ridge(.63,14,'#ffc04b',0,6)
  ridge(.695,13,'#eb9431',9,1)
  ridge(.77,16,'#bc6527',15,5)
  ridge(.87,11,'#733c22',21,2)
  // A fire lookout with illuminated windows and an antenna.
  const S = Math.max(.68,scale)
  function beam(a,b,d,e,size=1,color=ink) { line(tx+a*S,ty+b*S,tx+d*S,ty+e*S,color,size) }
  function rect(x,y,a,b,color=ink) { box(tx+x*S,ty+y*S,a*S,b*S,color) }
  for(const side of [-1,1]){
    beam(10*side,-30,16*side,5,2)
    beam(10*side,-30,-14*side,0)
    beam(12*side,-16,-13*side,0)
    beam(17*side,-35,17*side,-29)
    beam(15*side,-31,15*side,-5)
  }
  rect(-18,-30,37,3)
  rect(-18,-35,37,1)
  rect(-12,-44,25,14)
  for(let i=-10;i<=8;i+=5) rect(i,-42,4,6,i>0?'#e98e21':'#ffed92')
  for(let j=0;j<8;j++) rect(-16+j*1.8,-44-j,33-j*3.6,1.3)
  rect(5,-68,1,21)
  rect(4,-69,3,2,'#ea6022')
  rect(2,-61,7,1)
  rect(-8,-56,1,7)
  for(let i=0;i<6;i++) {
    const x=sx+(rand()-.65)*r*2, y=sy-r*.77+rand()*r*.72
    line(x-3,y-1,x,y+1,ink)
    line(x,y+1,x+3,y-2,ink)
  }
  for(let x=0;x<w;x++) {
    const y=h*.926-Math.exp(-Math.pow((x-tx)/(w*.167),2))*h*.31-h*.11*Math.cos(x*.025)*Math.min(1,Math.abs(x-tx)/70)-rand()*3
    box(x,y,1,h,ink)
    if(rand()<.32 && Math.abs(x-tx)>18*S) pine(x,y+3,(rand()*28+7)*scale,ink)
  }
  for(let i=0;i<20;i++) pine(w-rand()*w*.102,h*.89,(rand()*63+38)*scale,ink)
  const fade = small ? c.createLinearGradient(0,0,0,h*.415) : c.createLinearGradient(0,0,w*.64,0)
  fade.addColorStop(0,'#fffcf3')
  fade.addColorStop(small ? .45 : .42,'#fffcf3f7')
  fade.addColorStop(1,'#fffcf300')
  box(0,0,w,h,fade)
}
