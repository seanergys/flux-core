#!/bin/sh

test_description='Test bounded carbon-aware job declarations'

. $(dirname $0)/sharness.sh

test_under_flux 2 job -Slog-stderr-level=1

JOBSPEC=${SHARNESS_TEST_SRCDIR}/jobspec
Y2J="flux python ${JOBSPEC}/y2j.py"

# Check each invalid declaration separately: a bulk submission exit status
# would conceal an accepted invalid jobspec among other rejected jobspecs.
for spec in ${JOBSPEC}/invalid/carbon_*.yaml; do
    name=$(basename "$spec")
    test_expect_success "ingest rejects $name" "
        $Y2J <$spec >invalid.json &&
        test_must_fail flux job submit invalid.json 2>invalid.err &&
        grep attributes.system.carbon invalid.err
    "
done

test_expect_success 'bounded carbon declaration is accepted' '
    flux submit --wait \
        --setattr=carbon.aware=true --setattr=carbon.max-delay=21600 true
'

test_expect_success 'zero carbon delay is accepted' '
    flux submit --wait \
        --setattr=carbon.aware=true --setattr=carbon.max-delay=0 true
'

test_expect_success 'empty and disabled declarations do not opt in' '
    flux submit --wait --setattr=carbon={} true &&
    flux submit --wait --setattr=carbon.aware=false true
'

test_expect_success 'ingest rejects non-finite JSON numbers' '
    flux submit --dry-run true >base.json &&
    for value in NaN Infinity -Infinity; do
        jq ".attributes.system.carbon = {aware:true,\"max-delay\":0}" \
            base.json | sed "s/\"max-delay\": 0/\"max-delay\": $value/" \
            >nonfinite.json &&
        test_must_fail flux job submit nonfinite.json || return 1
    done
'

test_done
