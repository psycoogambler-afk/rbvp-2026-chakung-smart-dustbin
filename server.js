const express = require('express');
const cors = require('cors');
const path = require('path');

const app = express();
app.use(cors());
app.use(express.json());
app.use(express.static(__dirname));

let latestImageBase64 = null;
let lastFrameTimestamp = 0;
let latestResult = "EMPTY";
let latestEspIp = null;
let segregationLog = [];

app.get('/health', (req, res) => {
  res.status(200).json({
    status: 'OK',
    event: 'RBVP 2026',
    school: 'gsss chakung, soreng district sikkim, VK✨'
  });
});

function handleClassifyUpload(req, res) {
  if (!req.body || req.body.length === 0) {
    return res.status(400).send("EMPTY");
  }
  latestImageBase64 = `data:image/jpeg;base64,${req.body.toString('base64')}`;
  lastFrameTimestamp = Date.now();
  const espIpHeader = req.headers['x-esp-ip'] || req.headers['x-device-ip'];
  if (espIpHeader) {
    latestEspIp = String(espIpHeader).trim();
  }
  res.send(latestResult);
}

app.post('/api/classify', express.raw({ type: 'image/jpeg', limit: '2mb' }), handleClassifyUpload);
app.post('/api/esp32/upload', express.raw({ type: 'image/jpeg', limit: '2mb' }), handleClassifyUpload);

app.get('/api/frame', (req, res) => {
  res.json({
    image: latestImageBase64,
    timestamp: lastFrameTimestamp,
    result: latestResult,
    espIp: latestEspIp
  });
});

app.post('/api/result', (req, res) => {
  const { classification, item, category, confidence, source } = req.body;
  latestResult = classification || "EMPTY";

  if (category && item) {
    segregationLog.unshift({
      time: new Date().toLocaleTimeString('en-IN', { hour12: true }),
      item,
      category,
      confidence,
      source: source || 'LIVE'
    });
    if (segregationLog.length > 40) segregationLog.pop();
  }
  res.json({ ok: true });
});

app.get('/api/status', (req, res) => {
  res.json({
    result: latestResult,
    lastFrameTimestamp,
    logs: segregationLog
  });
});

app.get('*', (req, res) => {
  res.sendFile(path.join(__dirname, 'index.html'));
});

const PORT = process.env.PORT || 3000;
app.listen(PORT, '0.0.0.0', () => {
  console.log(`RBVP 2026 Server running on port ${PORT}`);
});
