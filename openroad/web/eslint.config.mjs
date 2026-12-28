// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Lint rules for the viewer, its tests, and the esbuild config, checked by
// //openroad/web/test:eslint_test.

import js from '@eslint/js';
import globals from 'globals';
import tseslint from 'typescript-eslint';

export default [
    js.configs.recommended,
    {
        languageOptions: { ecmaVersion: 2022, sourceType: 'module' },
        rules: {
            'no-unused-vars': ['error', { args: 'none', caughtErrors: 'none' }],
        },
    },
    ...tseslint.configs.recommended.map((config) => ({
        ...config,
        files: ['src/**/*.ts'],
    })),
    {
        files: ['src/**/*.ts'],
        rules: {
            '@typescript-eslint/no-unused-vars':
                ['error', { args: 'none', caughtErrors: 'none' }],
        },
    },
    {
        files: ['src/**/*.js', 'src/**/*.ts'],
        languageOptions: {
            globals: {
                ...globals.browser,
                // Set by leaflet-global.js and vendor-globals.js.
                L: 'readonly',
                THREE: 'readonly',
                netlistsvg: 'readonly',
                openroadSkin: 'readonly',
            },
        },
    },
    {
        files: ['esbuild.config.mjs', 'test/**/*.js'],
        languageOptions: { globals: { ...globals.node, ...globals.browser } },
    },
];
