import test from 'node:test'
import assert from 'node:assert/strict'
import { tradeCpuForGpu } from '../../tools/game.mjs'

test('tradeCpuForGpu accepts -1, 0, 1 (number or string); omitted or invalid is null (no manifest entry)', () => {
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: -1 } }), -1)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: 0 } }), 0)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: 1 } }), 1)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: '-1' } }), -1)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: '1' } }), 1)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: '0' } }), 0)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: 2 } }), null)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: -2 } }), null)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: 'bad' } }), null)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: '-0' } }), null)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: true } }), null)
  assert.equal(tradeCpuForGpu({ xr: {} }), null)
  assert.equal(tradeCpuForGpu({}), null)
  assert.equal(tradeCpuForGpu(null), null)
})
