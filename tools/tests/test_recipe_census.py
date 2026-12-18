"""The Surface recipe census reads every recipe folder of a copy (#725)."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import tempfile
import unittest

REPO=Path(__file__).resolve().parents[2]
census=runpy.run_path(str(REPO/'userspace/SurfinAir/corpus/recipe_census.py'))
# R3's copy of the Surface store (#722) and its custom_effect_fragment recipe, made at pipeline link time.
R3=REPO/'private/compiler/surface-capture-20261116T022128Z-r3'
R3_RECIPE='dd740958544e3117ec467c22be447fe03c7afd100cd22284ea3dd67ec774d63b'
RENDERBOX='System/Library/PrivateFrameworks/RenderBox.framework/Versions/A/Resources/default.metallib'
# The callee library: not in R3's copy (the recipe does not name it), so this Mac's IconRendering, whose
# clampToEdges_v1 has the signature custom_fn has in RenderBox.
ICONRENDERING='System/Library/PrivateFrameworks/IconRendering.framework/Versions/A/Resources/default.metallib'
COMPILER=Path(os.environ.get('BIGSURF_COMPILE_AIR',REPO/'build/n168-cpu-001/mesa/src/bigsurf/bigsurf-compile-air'))


class LoadRecipes(unittest.TestCase):
    def test_sandbox_spool_is_read_after_the_store_and_spools(self):
        with tempfile.TemporaryDirectory() as root:
            capture=Path(root)
            def put(folder,name,entry):
                (capture/folder).mkdir(exist_ok=True);(capture/folder/f'{name}.json').write_text(json.dumps({'v':1,'entry':entry}))
            put('recipes','a','store');put('spool','a','spool');put('spool','b','spool')
            put('spool-sandbox','b','sandbox');put('spool-sandbox','c','sandbox')
            rows={r['recipe']:(r['source'],r['entry']) for r in census['load_recipes'](capture)}
            self.assertEqual(rows,{'a':('recipes','store'),'b':('spool','spool'),'c':('spool-sandbox','sandbox')})


@unittest.skipUnless((R3/'spool-sandbox'/(R3_RECIPE+'.json')).is_file() and (R3/'libs'/RENDERBOX).is_file()
                     and Path('/'+ICONRENDERING).is_file() and COMPILER.is_file(), 'R3 copy, IconRendering or compile-air missing')
class LinkedRecipe(unittest.TestCase):
    """A recipe made at link time compiles with its linked function and is refused without it."""
    def test_custom_effect_fragment_compiles_with_its_linked_function(self):
        with tempfile.TemporaryDirectory() as root:
            root=Path(root);libs=root/'libs';(root/'air').mkdir()
            recipe=next(r for r in census['load_recipes'](R3) if r['recipe']==R3_RECIPE)
            for lib,source in ((recipe['library'].lstrip('/'),R3/'libs'/RENDERBOX),(ICONRENDERING,Path('/'+ICONRENDERING))):
                (libs/lib).parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(source,libs/lib)
            data=(libs/ICONRENDERING).read_bytes()
            callee=next(sha for sha,(f,_) in census['function_table'](data).items() if f['name']=='clampToEdges_v1')
            cache={};function,error=census['load_function'](libs,recipe,cache);self.assertIsNone(error)
            air=root/'air'/'caller.air';air.write_bytes(function['blob'])
            constants={str(c['index']):c['value'] for c in (census['decode_constant'](*c) for c in recipe['constants'])}
            code,_,err=census['run_compiler'](COMPILER,air,recipe['entry'],constants)
            self.assertNotEqual(code,0);self.assertIn('custom_fn.MTL_VISIBLE_FN_REF',err)
            recipe['linked']=[{'symbol':'custom_fn','function':'clampToEdges_v1','library':'/'+ICONRENDERING,
                               'library_sha256':hashlib.sha256(data).hexdigest(),'bitcode_sha256':callee}]
            linked,error=census['load_linked'](libs,recipe,cache,root);self.assertIsNone(error)
            code,out,err=census['run_compiler'](COMPILER,air,recipe['entry'],constants,linked)
            self.assertEqual(code,0,err);self.assertIn('constants=1',out)
            recipe['linked'][0]['bitcode_sha256']='0'*64
            self.assertIn('linked function clampToEdges_v1',census['load_linked'](libs,recipe,cache,root)[1])


VIDEOTOOLBOX=Path('/System/Library/Frameworks/VideoToolbox.framework/Versions/A/Resources/default.metallib')


@unittest.skipUnless(VIDEOTOOLBOX.is_file() and COMPILER.is_file(), 'VideoToolbox default.metallib or compile-air missing')
class LibraryWithoutFile(unittest.TestCase):
    """#721: a route line with library "-" compiles from the AIR the plugin kept, checked against its name."""
    def test_kept_air_compiles_and_a_wrong_name_is_not_taken(self):
        table=census['function_table'](VIDEOTOOLBOX.read_bytes())
        digest,(function,_)=next((k,v) for k,v in table.items() if v[0]['name']=='VTMTSComputeFunction')
        with tempfile.TemporaryDirectory() as root:
            root=Path(root);kept=root/'air-kept';kept.mkdir();(root/'out'/'air').mkdir(parents=True)
            (kept/f'.nvmtl-air.{digest}').write_bytes(function['blob'])
            (kept/f'.nvmtl-air.{"0"*64}').write_bytes(function['blob'])   # content is not its name: ignored
            self.assertEqual(list(census['kept_airs'](kept)),[digest])
            def item(bitcode):
                return {'stage':'kernel','entry':'VTMTSComputeFunction','library_sha12':'-','bitcode_sha12':bitcode,
                        'programs':{'iconservicesagent'},'routes':{'nir'},'sandboxed':set()}
            out=census['join_selected']([item(digest[:12]),item('0'*12)],[],root/'libs',root/'out',COMPILER,2,census['kept_airs'](kept))
            status={r['bitcode_sha12']:r['status'] for r in out['rows']}
            self.assertIn(status[digest[:12]],('compiled, no function constants','compiled with its constants unset'))
            self.assertEqual(status['0'*12],'library has no file, AIR not kept')
            self.assertFalse(out['every_selected_function_compiles'])


R4=next(iter(sorted((REPO/'private/compiler').glob('surface-capture-*-r4b'))),None)


@unittest.skipUnless(R4 and (R4/'recipes').is_dir(), "R4's second copy missing")
class SupersededRecipe(unittest.TestCase):
    """#721: a link-time recipe without its linked functions is superseded by a complete sibling with the same
    constants, and stays refused without one. R4's custom_effect_fragment recipes; the compile outcome is the one
    run R4's census read (linked: compiled; without: refused on custom_fn.MTL_VISIBLE_FN_REF)."""
    def rows(self,drop=()):
        recipes=[r for r in census['load_recipes'](R4) if r['entry']=='custom_effect_fragment' and r['recipe'][:10] not in drop]
        rows=[{'recipe':r['recipe'],'entry':r['entry'],'bitcode_sha256':r['bitcode_sha256'],'compiled':bool(r.get('linked')),
               'linked':r.get('linked',[]),'message':'' if r.get('linked') else
               census['NO_LINKED']+'call to non-inlined function custom_fn.MTL_VISIBLE_FN_REF'} for r in recipes]
        census['supersede'](rows,recipes)
        return {r['recipe'][:10]:r for r in rows}

    def gate(self,rows):
        r=next(iter(rows.values()))
        item={'stage':'fragment','entry':r['entry'],'library_sha12':'x','bitcode_sha12':r['bitcode_sha256'][:12],
              'programs':{'a'},'routes':{'nir'},'sandboxed':set()}
        with tempfile.TemporaryDirectory() as root:
            return census['join_selected']([item],list(rows.values()),Path(root)/'libs',Path(root),COMPILER,1)

    def test_superseded_with_a_complete_sibling_refused_without(self):
        rows=self.rows()
        self.assertEqual(rows['fc39992db8'].get('superseded_by','')[:10],'26119b1470')
        self.assertEqual(rows['dd74095854'].get('superseded_by','')[:10],'cb8ab31421')   # not b7a924d775: other constants
        self.assertEqual(rows['fc39992db8']['message'],census['SUPERSEDED'])
        self.assertTrue(self.gate(rows)['every_selected_function_compiles'])
        rows=self.rows(drop=('26119b1470',))
        self.assertNotIn('superseded_by',rows['fc39992db8'])
        self.assertTrue(rows['fc39992db8']['message'].startswith(census['NO_LINKED']))
        out=self.gate(rows)
        self.assertEqual(out['rows'][0]['status'],'recipe refused');self.assertFalse(out['every_selected_function_compiles'])


class ExcludedButSelected(unittest.TestCase):
    """An accepted N3.2 exclusion (#168) the capture shows selected is reported; an unselected one is not."""
    EXCLUSIONS=[{'kind':'actual-constants','function':'QuartzCore/air64-13/fixed_vert_lpf_spc'},
                {'kind':'imageblock-target','function':'QuartzCore/tile_simd_blur_5'}]

    def test_unselected_exclusions_are_not_reported(self):
        functions=[{'entry':'fixed_frag_lph_cph'}]
        self.assertEqual(census['excluded_but_selected'](self.EXCLUSIONS,functions,[{'entry':'blit'}],{'blit':1}),[])

    def test_each_selection_source_reports_the_function(self):
        for args in (([{'entry':'fixed_vert_lpf_spc'}],[],{}),([],[{'entry':'fixed_vert_lpf_spc'}],{}),
                     ([],[],{'fixed_vert_lpf_spc':2})):
            out=census['excluded_but_selected'](self.EXCLUSIONS,*args)
            self.assertEqual([e['function'] for e in out],['QuartzCore/air64-13/fixed_vert_lpf_spc'])
        out=census['excluded_but_selected'](self.EXCLUSIONS,[{'entry':'tile_simd_blur_5'}],[{'entry':'tile_simd_blur_5'}])
        self.assertEqual(out,[{'function':'QuartzCore/tile_simd_blur_5','kind':'imageblock-target','entry':'tile_simd_blur_5',
                               'seen_in':['recipes','route_files']}])


if __name__=='__main__':unittest.main()
