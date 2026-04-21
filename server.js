const express = require('express');
const fs = require('fs');
const cors = require('cors');

const app = express();
app.use(express.json());
app.use(cors());

const BASE = 'mnt';

// 📂 List files
app.get('/files', (req, res) => {
  try {
    const files = fs.readdirSync(BASE);
    res.json(files);
  } catch {
    res.status(500).send('Error reading directory');
  }
});

// 📖 Read file
app.get('/read/:file', (req, res) => {
  try {
    const data = fs.readFileSync(`${BASE}/${req.params.file}`, 'utf-8');
    res.send(data);
  } catch {
    res.status(404).send('File not found');
  }
});

// ✍️ Write
app.post('/write', (req, res) => {
  const { file, content } = req.body;
  try {
    fs.appendFileSync(`${BASE}/${file}`, content + '\n');
    res.send('Written');
  } catch {
    res.status(500).send('Write failed');
  }
});

// 🆕 Create
app.post('/create', (req, res) => {
  const { file } = req.body;
  try {
    fs.writeFileSync(`${BASE}/${file}`, '');
    res.send('Created');
  } catch {
    res.status(500).send('Create failed');
  }
});

// 🗑 Delete
app.delete('/delete/:file', (req, res) => {
  try {
    fs.unlinkSync(`${BASE}/${req.params.file}`);
    res.send('Deleted');
  } catch {
    res.status(404).send('Delete failed');
  }
});

app.listen(3000, () => console.log("Server running on http://localhost:3000"));