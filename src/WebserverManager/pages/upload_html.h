#pragma once
#include <Arduino.h>

const char UPLOAD_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta name='viewport' content='width=device-width, initial-scale=1'>
<link rel="stylesheet" href="/sc/style.css">
</head>
<body>
<div class='container'>
  <h1 class='device-name'>%APP_TITLE%</h1>
  <label for='file'>Choose a file:</label>
  <div class="file-input-wrapper">
    <input type='file' id='file' name='file' accept=".bin" onchange="onFileChange()">
    <span id="fileName">No file chosen</span>
  </div>
  <div id="progressText"></div>
  <button id="uploadBtn" onclick="doUpload()">Upload</button>
  <div id="spinnerContainer">
    <div class="spinner"></div>
    <p id="uploadMsg" style="text-align:center;margin-top:12px;font-size:16px"></p>
  </div>
</div>
<script>
  function onFileChange(){
    var f = document.getElementById('file');
    document.getElementById('fileName').textContent = f.files.length ? f.files[0].name : 'No file chosen';
  }
  function doUpload(){
    var fileInput = document.getElementById('file');
    if (!fileInput.files.length) return;
    fileInput.disabled = true;
    var btn = document.getElementById('uploadBtn');
    btn.style.display = 'none';
    var spinner = document.getElementById('spinnerContainer');
    var uploadMsg = document.getElementById('uploadMsg');
    var progressText = document.getElementById('progressText');
    spinner.style.display = 'block';
    uploadMsg.textContent = 'Uploading... 0%';
    var formData = new FormData();
    formData.append('file', fileInput.files[0]);
    var xhr = new XMLHttpRequest();
    xhr.open('POST', '/sc/upload', true);
    xhr.upload.onprogress = function(e){
      if(e.lengthComputable){
        uploadMsg.textContent = 'Uploading... ' + Math.round((e.loaded/e.total)*100) + '%';
      }
    };
    xhr.onload = function(){
      if(xhr.status === 200){
        uploadMsg.textContent = 'Rebooting...';
        setTimeout(checkOnline, 3000);
      } else {
        spinner.style.display = 'none';
        progressText.textContent = 'Upload failed!';
        progressText.style.display = 'block';
        fileInput.disabled = false;
        btn.style.display = 'block';
      }
    };
    xhr.onerror = function(){
      spinner.style.display = 'none';
      progressText.textContent = 'Upload error!';
      progressText.style.display = 'block';
      fileInput.disabled = false;
      btn.style.display = 'block';
    };
    xhr.send(formData);
  }
  // Called ~3 s after "Rebooting...": wait for the device to go down and come back, show the
  // version it now runs, then open the main page. Polls GET /sc/info (the server has no HEAD
  // handlers), each try cut off after 2 s - a rebooting device often just doesn't answer.
  var rbStart = 0;
  function checkOnline(){
    if (!rbStart) rbStart = Date.now();
    var msg = document.getElementById('uploadMsg');
    msg.textContent = 'Rebooting... ' + (Math.round((Date.now() - rbStart) / 1000) + 3) + ' s';
    // Give it time to really go down, so the old firmware isn't taken for the new one.
    if (Date.now() - rbStart < 4000) { setTimeout(checkOnline, 1000); return; }
    var ctl = new AbortController();
    var t = setTimeout(function(){ ctl.abort(); }, 2000);
    fetch('/sc/info', {cache: 'no-store', signal: ctl.signal})
      .then(function(r){ clearTimeout(t); if (!r.ok) throw 0; return r.json(); })
      .then(function(d){
        msg.textContent = 'Back online, version ' + d.version + '. Opening the main page...';
        setTimeout(function(){ window.location.href = '/'; }, 4000);   // long enough to read
      })
      .catch(function(){
        clearTimeout(t);
        if (Date.now() - rbStart > 90000) {
          msg.textContent = 'The device did not come back within 90 s. Check it, then open the main page by hand.';
          return;
        }
        setTimeout(checkOnline, 1000);
      });
  }
</script>
</body>
</html>
)rawliteral";
