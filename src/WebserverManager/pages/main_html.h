#pragma once
#include <Arduino.h>

const char PAGE_HTML_PART1[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta name='viewport' content='width=device-width, initial-scale=1'>
<link rel="stylesheet" href="/sc/style.css">
</head>
<body>
<div class='container'>
  <h1 class='device-name'>%APP_TITLE%</h1>
  <div class='info-row' id='sock' style='display:none'><b>SocketClient:</b> <span id='sockState'></span></div>
  <div id='info'></div>
  <pre id='status' style='margin:16px 0'></pre>
  
</div>
<script>
  // SocketClient state, from /sc/info's "socket" field; refreshed every 2 s.
  var SOCK_TEXT={'off':'Off','wifi off':'Off (WiFi is off)','no wifi':'On, waiting for WiFi...',
                 'connecting':'On, connecting...','connected':'On, connected'};
  function showSock(d){
    if(!('socket' in d))return;
    var s=document.getElementById('sockState');
    s.textContent=SOCK_TEXT[d.socket]||d.socket;
    s.style.color=d.socket==='connected'?'#388e3c':(d.socket==='connecting'||d.socket==='no wifi'?'#f57c00':'');
    document.getElementById('sock').style.display='';
  }
  fetch('/sc/info').then(r=>r.json()).then(d=>{
    showSock(d);
    var html='';
    Object.entries(d).forEach(function(e){
      if(e[0]==='app'||e[0]==='version'||e[0]==='socket')return;
      html+='<div class="info-row"><b>'+e[0]+':</b> '+e[1]+'</div>';
    });
    document.getElementById('info').innerHTML=html;
  }).catch(function(){});
  setInterval(function(){ fetch('/sc/info').then(r=>r.json()).then(showSock).catch(function(){}); },2000);
  fetch('/sc/status').then(r=>r.text()).then(function(t){
    try{t=JSON.stringify(JSON.parse(t),null,2);}catch(e){}
    document.getElementById('status').textContent=t;
  }).catch(function(){});
</script>
</body>
</html>
)rawliteral";
