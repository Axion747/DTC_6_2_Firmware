import { useState, useEffect } from 'preact/hooks'
import './App.css'

export function App() {
  const [chipInfo, setChipInfo] = useState(null)
  const [loading, setLoading] = useState(true)
  const [error, setError] = useState(null)

  useEffect(() => {
    const fetchChipInfo = async () => {
      try {
        setLoading(true)
        // Change IP to your ESP32's IP address
        const response = await fetch('http://192.168.4.1/api/chip-info')
        
        if (!response.ok) {
          throw new Error(`HTTP ${response.status}`)
        }
        
        const data = await response.json()
        setChipInfo(data)
        setError(null)
      } catch (err) {
        console.error('Fetch error:', err)
        setError(err.message)
      } finally {
        setLoading(false)
      }
    }

    fetchChipInfo()
    
    // Refresh every 2 seconds
    const interval = setInterval(fetchChipInfo, 2000)
    return () => clearInterval(interval)
  }, [])

  return (
    <div className="container">
      <h1>ESP32 Chip Status</h1>
      
      {loading && <p className="status loading">⏳ Loading...</p>}
      
      {error && (
        <div className="status error">
          <p> Error: {error}</p>
          <p style={{ fontSize: '12px' }}>
            Make sure ESP32 is running and update the IP in App.jsx
          </p>
        </div>
      )}
      
      {chipInfo && (
        <div className="status success">
          <h2>✓ Connected!</h2>
          
          <div className="chip-info">
            <div className="info-row">
              <span className="label">Chip Model:</span>
              <span className="value">{chipInfo.model_name}</span>
            </div>
            
            <div className="info-row">
              <span className="label">CPU Cores:</span>
              <span className="value">{chipInfo.cores}</span>
            </div>
            
            <div className="info-row">
              <span className="label">Revision:</span>
              <span className="value">{chipInfo.revision}</span>
            </div>
            
            <div className="info-row">
              <span className="label">Uptime:</span>
              <span className="value">{(chipInfo.uptime_ms / 1000).toFixed(1)}s</span>
            </div>
            
            <h3>Features:</h3>
            <ul className="features">
              {Object.entries(chipInfo.features_available).map(([key, available]) => (
                <li key={key} className={available ? 'enabled' : 'disabled'}>
                  {available ? '✓' : '✗'} {key.replace(/_/g, ' ')}
                </li>
              ))}
            </ul>
          </div>
        </div>
      )}
    </div>
  )
}
