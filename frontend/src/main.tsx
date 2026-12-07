import { StrictMode } from 'react'
import { createRoot } from 'react-dom/client'
// Barlow Semi Condensed (OFL): 400 for the big readings, 600 for the card
// labels. Latin glyphs only (two ~22 KB woff2 files, bundled, so it also
// works offline).
import '@fontsource/barlow-semi-condensed/latin-400.css'
import '@fontsource/barlow-semi-condensed/latin-600.css'
import './index.css'
import App from './App.tsx'

createRoot(document.getElementById('root')!).render(
  <StrictMode>
    <App />
  </StrictMode>,
)
