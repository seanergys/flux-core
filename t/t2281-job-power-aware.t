#!/bin/sh
test_description='Test reduced-power consent declarations'

. $(dirname $0)/sharness.sh

test_under_flux 1 job -Slog-stderr-level=1

JOBSPEC=${SHARNESS_TEST_SRCDIR}/jobspec
VALIDATE1=${FLUX_BUILD_DIR}/t/util/jobspec1-validate

# Check fixtures individually: an aggregate validator exit status can hide
# acceptance of one invalid input behind rejection of another.
for jobspec in ${JOBSPEC}/invalid/power*.yaml; do
	test_expect_success "power: validators reject $(basename $jobspec)" "
		flux python \${JOBSPEC}/y2j.py <${jobspec} >invalid.json &&
		test_must_fail \${VALIDATE1} <invalid.json &&
		test_must_fail flux job-validator --plugins=jobspec \\
			--jobspec-only <invalid.json
	"
done
for jobspec in ${JOBSPEC}/valid_v1/power*.yaml; do
	test_expect_success "power: validators accept $(basename $jobspec)" "
		flux python \${JOBSPEC}/y2j.py <${jobspec} >valid.json &&
		\${VALIDATE1} <valid.json &&
		flux job-validator --plugins=jobspec --jobspec-only <valid.json
	"
done

test_expect_success 'power: submit and run expose identical options' '
	for command in submit run; do
		flux $command --dry-run --power-aware \
			--power-min-percent=50 true >$command.json &&
		jq -e ".attributes.system.power == \
			{\"aware\":true, \"min-percent\":50}" $command.json || return 1
	done
'
test_expect_success 'power: batch and alloc expose the same declaration' '
	flux batch --dry-run -n1 --wrap --power-aware \
		--power-min-percent=50 true >batch.json &&
	flux alloc --dry-run -n1 --power-aware \
		--power-min-percent=50 >alloc.json &&
	jq -e ".attributes.system.power == \
		{\"aware\":true, \"min-percent\":50}" batch.json alloc.json
'
test_expect_success 'power: no declaration by default and no implicit floor' '
	flux submit --dry-run true >default.json &&
	jq -e ".attributes.system | has(\"power\") | not" default.json &&
	flux submit --dry-run --power-aware true >aware.json &&
	jq -e ".attributes.system.power == {\"aware\":true}" aware.json
'
test_expect_success 'power: bounds require the dedicated consent flag' '
	test_must_fail flux submit --dry-run --power-min-percent=50 true &&
	test_must_fail flux submit --dry-run --power-min-percent=50 \
		-S power.aware=true true
'
test_expect_success 'power: reject invalid dedicated numeric input' '
	for value in 0 -1 100.1 nan inf -inf nonsense; do
		test_must_fail flux submit --dry-run --power-aware \
			--power-min-percent=$value true || return 1
	done
'
test_expect_success 'power: generic attributes retain final precedence' '
	flux submit --dry-run --power-aware -S power.aware=false true >false.json &&
	jq -e ".attributes.system.power == {\"aware\":false}" false.json &&
	flux submit --dry-run -S power.min-percent=0 -S power.min-percent=50 \
		-S power.aware=true true >override.json &&
	jq -e ".attributes.system.power[\"min-percent\"] == 50" override.json &&
	test_must_fail flux submit --dry-run --power-aware \
		--power-min-percent=0 -S power.min-percent=50 true &&
	test_must_fail flux submit --dry-run --power-aware \
		--power-min-percent=50 -S power.aware=false true
'
test_expect_success 'power: raw declarations work without dedicated flags' '
	flux submit --dry-run -S power.aware=true -S power.min-percent=100 \
		true >raw.json &&
	jq -e ".attributes.system.power == \
		{\"aware\":true, \"min-percent\":100}" raw.json &&
	test_must_fail flux submit --dry-run -S power.min-percent=50 true &&
	test_must_fail flux submit --dry-run -S power.aware=1 true &&
	test_must_fail flux submit --dry-run -S power.awre=true true
'
test_expect_success 'power: bulksubmit expands a numeric floor template' '
	flux bulksubmit --urgency=hold --power-aware --power-min-percent={} \
		true ::: 25 50 >bulk.ids &&
	for id in $(cat bulk.ids); do
		flux job info $id jobspec && flux cancel $id || return 1
	done >bulk.json &&
	jq -s -e "map(.attributes.system.power[\"min-percent\"]) | sort == [25,50]" \
		bulk.json
'
test_expect_success 'power: declaration is not updatable after submission' '
	id=$(flux submit --urgency=hold --power-aware sleep 300) &&
	test_must_fail flux update $id power.aware=false &&
	flux cancel $id
'

test_expect_success 'power: job-list reports declarations and optional floor' '
	id=$(flux submit --power-aware --power-min-percent=50 true) &&
	flux job wait-event $id clean &&
	test "$(flux jobs -no {power_aware} $id)" = True &&
	flux jobs --json $id >bounded.json &&
	jq -e ".power_aware == true and .power_min_percent == 50" \
		bounded.json &&
	id=$(flux submit --power-aware true) &&
	flux job wait-event $id clean &&
	flux jobs --json $id >unbounded.json &&
	jq -e ".power_aware == true and \
		(has(\"power_min_percent\") | not)" unbounded.json &&
	test -z "$(flux jobs -no {power_min_percent} $id)"
'
test_expect_success 'power: normal and explicitly disabled jobs report false' '
	for declaration in absent disabled empty; do
		case $declaration in
		absent) id=$(flux submit true) ;;
		disabled) id=$(flux submit -S power.aware=false true) ;;
		empty) id=$(flux submit -S power={} true) ;;
		esac &&
		flux job wait-event $id clean &&
		test "$(flux jobs -no {power_aware} $id)" = False &&
		flux jobs --json $id >$declaration.json &&
		jq -e ".power_aware == false and \
			(has(\"power_min_percent\") | not)" $declaration.json || return 1
	done
'
test_expect_success 'power: job-list reload preserves declarations' '
	id=$(flux submit --power-aware --power-min-percent=50 true) &&
	flux job wait-event $id clean &&
	flux module reload job-list &&
	flux jobs --json $id >reload.json &&
	jq -e ".power_aware == true and .power_min_percent == 50" \
		reload.json
'

# Carbon is an unknown system attribute in a power-only build.
test_expect_success 'power: malformed metadata preserves counts and other consent' '
	flux submit --dry-run -n2 true >listing-base.json &&
	for declaration in 42 "{\"aware\":true,\"min-percent\":\"invalid\"}" \
		"{\"aware\":true,\"min-percent\":0}" "{\"min-percent\":50}"; do
		jq --argjson power "$declaration" \
			".attributes.system.power = \$power |
			 .attributes.system.carbon = {aware:true,\"max-delay\":0}" \
			listing-base.json \
			>malformed-power.json &&
		id=$(flux job submit --urgency=0 --flags=novalidate \
			malformed-power.json) &&
		for phase in initial reload; do
			if test "$phase" = reload; then
				flux module reload job-list || return 1
			fi &&
			flux jobs --json $id >malformed-job.json &&
			jq -e ".ntasks == 2 and .ncores == 2 and \
				.power_aware == false and \
				(has(\"power_min_percent\") | not) and \
				((has(\"carbon_aware\") | not) or \
				 (.carbon_aware == true and .carbon_max_delay == 0))" \
				malformed-job.json \
				|| return 1
		done &&
		flux cancel $id || return 1
	done
'

test_done
