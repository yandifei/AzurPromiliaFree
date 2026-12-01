import assert from 'node:assert/strict'
import { resolve } from 'node:path'
import { pathToFileURL } from 'node:url'

const sourcePath = process.argv[2]
if (!sourcePath) {
  throw new Error('用法: node verify_yoyo_gacha.mjs <yoyo-plugin/utils/gacha/analyze.js>')
}

const { analyzeCharacterGacha, mergeGachaRecords, normalizeGachaRecord } =
  await import(pathToFileURL(resolve(sourcePath)).href)

const records = [1, 9, 8, 2, 10].map((category, index) => ({
  record_id: String(index + 1),
  category,
  item_id: 100 + index,
  item_type: [2, 10].includes(category) ? 9 : 1,
  stars: category === 8 ? 5 : 3,
  gacha_time_raw: 1000 + index,
}))

const summary = analyzeCharacterGacha({ gacha: records })
assert.equal(summary.totalPulls, 5)
assert.equal(summary.fiveStarCount, 1)
const tracks = summary.visibleTrackPools.map(pool => pool.category)
assert.deepEqual([...tracks].sort((a, b) => a - b), [1, 2, 9, 10])

const original = records[0]
for (const index of [undefined, 0, 1]) {
  assert.equal(normalizeGachaRecord({ ...original, reward_index: index }).reward_index, 1)
}
const repeated = mergeGachaRecords([original], [{ ...original, reward_index: 0, verified: true, gacha_time_raw: 2000 }])
assert.equal(repeated.totalCount, 1)
assert.equal(repeated.addedCount, 0)
assert.equal(repeated.conflicts.length, 0)
assert.equal(repeated.gacha[0].gacha_time_raw, original.gacha_time_raw)

const changed = mergeGachaRecords([original], [{ ...original, item_id: 999 }])
assert.equal(changed.totalCount, 1)
assert.equal(changed.conflicts.length, 1)
assert.equal(changed.gacha[0].item_id, 999)

console.log(JSON.stringify({
  total_pulls: summary.totalPulls,
  five_star_characters: summary.fiveStarCount,
  visible_track_categories: tracks,
  repeated_row_count: repeated.totalCount,
  changed_item_conflict_count: changed.conflicts.length,
}, null, 2))
