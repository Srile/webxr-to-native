import test from 'node:test'
import assert from 'node:assert/strict'
import { tradeCpuForGpu } from '../../tools/game.mjs'

test('tradeCpuForGpu accepts -1, 0, 1 (number or string) and defaults to 0 for omitted or invalid values', () => {
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: -1 } }), -1)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: 0 } }), 0)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: 1 } }), 1)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: '-1' } }), -1)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: '1' } }), 1)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: 2 } }), 0)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: -2 } }), 0)
  assert.equal(tradeCpuForGpu({ xr: { tradeCpuForGpu: 'bad' } }), 0)
  assert.equal(tradeCpuForGpu({}), 0)
  assert.equal(tradeCpuForGpu(null), 0)
})
