// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

import assert from 'node:assert/strict';
import test from 'node:test';

import {groupingInput, readResult} from '../../chrome/browser/resources/organizer_panel/task_inference.ts';
import {TaskWindow} from '../../chrome/browser/resources/organizer_panel/task_window.ts';

test('model sees only permitted metadata for the tab and its opener', () => {
  const w = new TaskWindow();
  for (const id of [1, 2, 3])
    w.open(id, id);
  const pages = [
    {
      id: 1,
      title: 'Source',
      url: 'https://user:password@example.org/path?q=SECRET#fragment',
      opener: null
    },
    {
      id: 2,
      title: 'https://example.org/doc?key=SECRET',
      url: 'https://example.org/doc?key=SECRET',
      opener: 1,
      body: 'PRIVATE BODY'
    },
    {id: 3, title: 'Local file', url: 'file:///private/path', opener: null},
  ];
  const input = groupingInput(w, pages, false);
  assert.deepEqual(input.tabs.map(t => t.id), [1, 2]);
  assert.deepEqual(
      input.tabs[1].source,
      {id: 1, title: 'Source', domain: 'example.org', path: '/path'});
  assert.doesNotMatch(
      JSON.stringify(input),
      /SECRET|fragment|password|PRIVATE BODY|private\/path/);
  w.moveManually(2, null, 5);
  assert.deepEqual(groupingInput(w, pages, true).tabs.map(t => t.id), [1]);
});

test(
    'rejects unknown IDs, manual groups, and double assignments in model text',
    () => {
      const w = new TaskWindow();
      w.groups.set('hand', {
        id: 'hand',
        kind: 'manual',
        name: 'fixed',
        description: '',
        pinned: false
      });
      w.groups.set('auto', {
        id: 'auto',
        kind: 'automatic',
        name: 'release',
        description: '',
        pinned: false
      });
      const result = readResult(
          JSON.stringify({
            moves: [
              {id: 101, target: 'auto'}, {id: 1, target: 'hand'},
              {id: 2, target: 'auto'}, {id: 2, target: null}
            ],
            suggestions: [{name: 'Review invoice', tabs: [2, 1, 1, 3, 101]}],
          }),
          new Set([1, 2, 3]), w.groups);
      assert.deepEqual(result, {
        moves: [{id: 2, target: 'auto'}],
        suggestions: [{name: 'Review invoice', tabs: [1, 3]}]
      });
    });

test('a proposal with the exact existing task name reuses its group', () => {
  const w = new TaskWindow();
  w.groups.set('id', {
    id: 'id',
    name: 'Release',
    kind: 'automatic',
    description: '',
    pinned: false
  });
  const reply = JSON.stringify(
      {moves: [], suggestions: [{name: 'Release', tabs: [2, 3]}]});
  assert.deepEqual(
      readResult(reply, new Set([2, 3]), w.groups).moves,
      [{id: 2, target: 'id'}, {id: 3, target: 'id'}]);
  w.groups.set('another', {
    id: 'another',
    name: 'Release',
    kind: 'manual',
    description: '',
    pinned: false
  });
  assert.deepEqual(
      readResult(reply, new Set([2, 3]), w.groups),
      {moves: [], suggestions: []});
});
