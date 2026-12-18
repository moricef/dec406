// Alert status of a beacon in plain words (alert_exclusion of dec406).
export const exclusionLabel = {
  eligible: 'alertable',
  'self-test': 'auto-test',
  'test protocol': 'test',
  orbitography: 'orbitographie',
  'no identification': 'sans identification',
  'not valid': 'invalide',
}

export const statusLabel = (x) => exclusionLabel[x] ?? x ?? ''
