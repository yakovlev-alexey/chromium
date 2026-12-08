// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Run with Node 24 and an explicitly selected, locally installed model tag.
import assert from 'node:assert/strict';

import {GROUPING_INSTRUCTION, groupingInput, groupingSchema, readResult} from '../../chrome/browser/resources/organizer_panel/task_inference.ts';
import {TaskWindow} from '../../chrome/browser/resources/organizer_panel/task_window.ts';

const model = process.argv[2];
assert.ok(
    model, 'Pass the installed local Ollama model as the first argument.');
const origin = 'http://127.0.0.1:11434';
async function post(route, body) {
  const response = await fetch(origin + route, {
    method: 'POST',
    redirect: 'error',
    headers: {'Content-Type': 'application/json'},
    body: JSON.stringify(body),
    signal: AbortSignal.timeout(120000),
  });
  assert.equal(response.status, 200);
  return response.json();
}
const details = await post('/api/show', {model});
assert.ok(details.model_info && !details.remote_model && !details.remote_host);
const titles = [
  'Двойное списание оплаты — разбор INC-42',
  'INC-42 — журнал повторного платежа',
  'INC-42 — проверка исправления двойного списания',
  'Рецепт пирога',
  'Расписание пригородных поездов',
  'Биография архитектора',
];
const pages = titles.map(
    (title, i) => ({
      id: i + 1,
      title,
      url: 'https://docs.example.test/document/' + (i + 1) + '?secret=fixture',
      opener: i === 1 || i === 2 ? 1 : null,
    }));
const state = new TaskWindow();
for (const tab of pages)
  state.open(tab.id, 1000 + tab.id);
async function query() {
  const input = groupingInput(state, pages, false);
  const metadata = JSON.stringify(input);
  assert.ok(!metadata.includes('secret'));
  const answer = await post('/api/generate', {
    model,
    system: GROUPING_INSTRUCTION,
    stream: false,
    think: false,
    options: {temperature: 0},
    format: groupingSchema(input),
    prompt:
        'Organize these tabs. Identify the specific shared task and exclude singletons. Input:\n' +
        metadata,
  });
  return readResult(
      answer.response, new Set(pages.map(t => t.id)), state.groups);
}
const first = await query();
assert.equal(first.suggestions.length, 1);
assert.deepEqual(first.suggestions[0].tabs.toSorted(), [1, 2, 3]);
state.groups.set('release42', {
  id: 'release42',
  name: 'Разобрать двойное списание INC-42',
  description: 'Исследуем повторное списание оплаты и проверяем исправление',
  kind: 'automatic',
  pinned: false,
});
const second = await query();
assert.deepEqual(
    second.moves.filter(m => m.target === 'release42')
        .map(m => m.id)
        .toSorted(),
    [1, 2, 3]);
assert.equal(second.suggestions.length, 0);
console.log(JSON.stringify({model, discovery: first, existingGroup: second}));
